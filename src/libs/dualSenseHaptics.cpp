#include "graphics/presentation/vrInput.h"
#include "libs/hapticShape.h"
#include "libs/dualSenseHaptics.h"

#include "common/logging/log.h"
#include "common/threads.h"
#include "libs/controller.h"
#include "libs/dualSenseBluetooth.h"
#include "libs/steamGripHaptics.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef __linux__
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sound/asound.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace Libs::Controller::DualSenseHaptics {

struct Stream {
	uint32_t                    freq       = 0;
	bool                        speaker    = false;
	int                         controller = -1;
	SDL_AudioStream*            sdl        = nullptr;
	DualSenseBluetooth::Stream* bluetooth  = nullptr;
	SDL_AudioDeviceID           device     = 0;
	uint64_t                    next_check = 0;
	std::vector<float>          buffer;
	// For the headset's controllers: what each side feels like (each port goes on with its own sound), and the sound with its volume.
	Haptics::Shaper             shapers[2];
	std::vector<float>          shaped;
	// KYTY_DUALSENSE_BT_HAPTICS=0: the motors' last values and when they were sent (rate limit).
	uint16_t                    motor_low  = 0;
	uint16_t                    motor_high = 0;
	uint64_t                    motor_ms   = 0;
	bool                        motor_logged = false;
	// "[pad-audio]" line in live.log every STAT_MS: what the title sends to the pad (before and after its volume and
	// gains, per side), so a silent side can be told from a zero gain without the full log.
	struct {
		uint64_t start_ms      = 0;
		uint64_t blocks        = 0;
		uint64_t frames        = 0;
		uint64_t left_to_right = 0; // speaker blocks played from the left side (right silent)
		double   raw_sq[2]     = {0.0, 0.0};
		double   out_sq[2]     = {0.0, 0.0};
		uint32_t channels      = 0;
		int      volume[2]     = {0, 0};
		float    gain[2]       = {1.0f, 1.0f};
		float    scale         = 1.0f; // the pad's speaker volume or vibration intensity setting
	} stat;
};

namespace {

constexpr int      FRAME_BYTES  = 4 * sizeof(float);
constexpr uint32_t MAX_QUEUE_MS = 80;
// KYTY_DUALSENSE_BT_HAPTICS=0: a DualSense on Bluetooth gets no haptic audio (report 0x39, ~47 large reports a second, more
// than some Bluetooth links carry: BlueZ drops the controller, bluez#2431). Its haptics drive the rumble motors instead, at
// most every MOTOR_MIN_MS, and its speaker port is refused, so the pad speaker's sound plays on the main output (as when
// no DualSense takes it, audio.cpp). USB is unchanged.
constexpr uint64_t MOTOR_MIN_MS = 50;
// Rumble made from haptics on a wireless pad: at most every MOTOR_MIN_MS_WIRELESS, in MOTOR_LEVELS steps per motor (SDL
// sends no report for an unchanged value, so nearby values cost nothing). A DualShock 4 over Bluetooth takes a 78-byte
// output report per change; with up to 20 a second one lost its input while BlueZ reported EAGAIN on output writes
// (PR #75). 10 a second is under a quarter of the ~47 a second that already drops some links (bluez#2431).
constexpr uint64_t MOTOR_MIN_MS_WIRELESS = 100;
constexpr uint32_t MOTOR_LEVELS          = 16;
constexpr uint64_t STAT_MS               = 10000;

void StatLine(Stream* stream, int controller, bool wireless) {
	auto&          s   = stream->stat;
	const uint64_t now = SDL_GetTicks();
	if (s.start_ms == 0) {
		s.start_ms = now;
	}
	if (now - s.start_ms < STAT_MS || s.frames == 0) {
		return;
	}
	const auto rms = [&](double sq) { return std::sqrt(sq / static_cast<double>(s.frames)); };
	char       line[384];
	std::snprintf(line, sizeof(line),
	              "[pad-audio] %s controller=%d %s window=%.1fs blocks=%llu ch=%u rms_in L/R=%.4f/%.4f rms_out L/R=%.4f/%.4f "
	              "volume=%d/%d gain=%.2f/%.2f scale=%.2f right_from_left=%llu",
	              stream->speaker ? "speaker" : "haptics", controller, wireless ? "bluetooth" : "usb",
	              static_cast<double>(now - s.start_ms) / 1000.0, static_cast<unsigned long long>(s.blocks), s.channels,
	              rms(s.raw_sq[0]), rms(s.raw_sq[1]), rms(s.out_sq[0]), rms(s.out_sq[1]), s.volume[0], s.volume[1],
	              static_cast<double>(s.gain[0]), static_cast<double>(s.gain[1]), static_cast<double>(s.scale),
	              static_cast<unsigned long long>(s.left_to_right));
	LOGF("%s\n", line);
	s          = {};
	s.start_ms = now;
}

// KYTY_PAD_HAPTIC_RUMBLE=0: a pad without haptic audio (not a DualSense, not a Steam Controller (2026)) gets no rumble
// made from the title's haptics; its normal vibration requests (scePadSetVibration) still rumble it. Some titles stream
// a vehicle's engine through the haptics port, which then rumbles the pad without a break while driving.
bool HapticRumbleOff() {
	static const bool off = [] {
		const char* v = SDL_getenv("KYTY_PAD_HAPTIC_RUMBLE");
		return v != nullptr && v[0] == '0' && v[1] == '\0';
	}();
	return off;
}

bool BluetoothHapticsOff() {
	static const bool off = [] {
		const char* v = SDL_getenv("KYTY_DUALSENSE_BT_HAPTICS");
		return v != nullptr && v[0] == '0' && v[1] == '\0';
	}();
	return off;
}
Common::Mutex      g_mutex;
int                g_controller      = -1;
int                g_haptics_streams = 0;
uint8_t            g_large_motor = 0, g_small_motor = 0;
uint64_t           g_rumble_until = 0, g_haptics_until = 0;
constexpr uint64_t HEADPHONE_CHECK_MS   = 2000;
int                g_speaker_controller = -1;
bool               g_speaker_headphones = false;
uint64_t           g_speaker_headphone_check = 0;
std::map<int, int> g_speaker_streams;

// The ALSA card of a wired pad's own sound device, -1: not known. The pad (/dev/hidraw<N>) and the card hang under the same USB device.
// Must be called without holding g_mutex or SDL_LockJoysticks().
#ifdef KYTY_TEST_PAD_SOUND_CARD
int PadSoundCard(int controller) {
	return KYTY_TEST_PAD_SOUND_CARD(controller);
}
#elif defined(__linux__)
// <prefix><digits>: the digits' value, else -1.
int NumberAfter(const std::string& name, std::string_view prefix) {
	if (name.size() <= prefix.size() || name.size() > prefix.size() + 6 || name.compare(0, prefix.size(), prefix) != 0 ||
	    !std::all_of(name.begin() + static_cast<std::ptrdiff_t>(prefix.size()), name.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) {
		return -1;
	}
	return std::stoi(name.substr(prefix.size()));
}
int PadSoundCard(int controller) {
	std::string hid_path;
	SDL_LockJoysticks();
	if (auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller)); pad != nullptr) {
		if (const char* path = SDL_GetGamepadPath(pad); path != nullptr) {
			hid_path = path;
		}
	}
	SDL_UnlockJoysticks();
	const auto hid_name = hid_path.substr(hid_path.find_last_of('/') + 1);
	if (NumberAfter(hid_name, "hidraw") < 0) {
		return -1;
	}
	std::error_code       ec;
	const auto            dev = std::filesystem::canonical("/sys/class/hidraw/" + hid_name + "/device", ec);
	std::filesystem::path usb_dir;
	for (auto cur = dev; !ec && cur != cur.parent_path() && cur != "/sys/devices"; cur = cur.parent_path()) {
		std::error_code none;
		if (std::filesystem::exists(cur / "idVendor", none)) {
			usb_dir = cur;
			break;
		}
	}
	if (usb_dir.empty()) {
		return -1;
	}
	const std::string usb_prefix = usb_dir.string() + "/";
	for (std::filesystem::directory_iterator it("/sys/class/sound", ec), end; !ec && it != end; it.increment(ec)) {
		const int card = NumberAfter(it->path().filename().string(), "card");
		if (card < 0) {
			continue;
		}
		std::error_code card_ec;
		const auto      card_dev = std::filesystem::canonical(it->path() / "device", card_ec);
		if (!card_ec && card_dev.string().compare(0, usb_prefix.size(), usb_prefix) == 0) {
			return card;
		}
	}
	return -1;
}
#else
int PadSoundCard(int) {
	return -1;
}
#endif

#ifdef KYTY_TEST_HEADPHONES_CONNECTED
bool HeadphonesConnected(int controller) {
	return KYTY_TEST_HEADPHONES_CONNECTED(controller);
}
#else
bool HeadphonesConnected(int controller) {
	// Must be called without holding g_mutex or SDL_LockJoysticks().
#ifdef __linux__
	const int card = PadSoundCard(controller);
	if (card < 0) {
		return false;
	}
	const std::string ctl_path = "/dev/snd/controlC" + std::to_string(card);
	const int         fd       = ::open(ctl_path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	snd_ctl_elem_value val {};
	val.id.iface = SNDRV_CTL_ELEM_IFACE_CARD;
	std::strncpy(reinterpret_cast<char*>(val.id.name), "Headphone Jack", sizeof(val.id.name) - 1);
	const int rc = ::ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val);
	::close(fd);
	return rc == 0 && val.value.integer.value[0] != 0;
#else
	(void)controller;
	return false;
#endif
}
#endif

// Several wired DualSenses: SDL names their sound devices alike and does not tell which card is behind one. So a new one
// gets silence for a moment, and the card that starts to run meanwhile is its card. On a thread of its own (the sound of the
// title goes on), once per device; a device id names one connection, as a pad's id does.
class DeviceCards {
public:
	~DeviceCards() { Stop(); }
	// The device among `devices` that is `card`'s; 0: none, or not known yet (*pending: ask again soon).
	SDL_AudioDeviceID Find(const std::vector<SDL_AudioDeviceID>& devices, int card, bool* pending) {
#ifdef KYTY_TEST_DEVICE_CARD
		*pending = false;
		for (const auto device: devices) {
			if (KYTY_TEST_DEVICE_CARD(device) == card) {
				return device;
			}
		}
		return 0;
#else
		std::vector<SDL_AudioDeviceID> unknown;
		std::lock_guard                lock(m_mutex);
		for (const auto device: devices) {
			const auto it = m_cards.find(device);
			if (it != m_cards.end() && it->second.card == card) {
				return device;
			}
			if (it == m_cards.end() || (it->second.card < 0 && it->second.tries < MAX_TRIES)) {
				unknown.push_back(device);
			}
		}
		*pending = m_busy;
#ifdef __linux__
		// (Not while Stop() waits for the thread, which needs m_mutex itself.)
		std::unique_lock thread_lock(m_thread_mutex, std::try_to_lock);
		if (thread_lock.owns_lock() && !m_busy && !unknown.empty() && SDL_GetTicks() >= m_next) {
			if (m_thread.joinable()) {
				m_thread.join(); // it is done
			}
			m_busy   = true;
			m_stop   = false;
			m_thread = std::thread([this, unknown = std::move(unknown)] { Look(unknown); });
			*pending = true;
		}
#endif
		return 0;
#endif
	}
	// The only pad and the only device: they belong together, also when a second pad comes while this one plays.
	void Note(SDL_AudioDeviceID device, int controller) {
#ifndef KYTY_TEST_DEVICE_CARD
		{
			std::lock_guard lock(m_mutex);
			if (const auto it = m_cards.find(device); it != m_cards.end() && it->second.card >= 0) {
				return;
			}
		}
		if (const int card = PadSoundCard(controller); card >= 0) {
			std::lock_guard lock(m_mutex);
			m_cards[device].card = card;
		}
#else
		(void)device;
		(void)controller;
#endif
	}
	void Stop() {
		m_stop = true;
		std::lock_guard lock(m_thread_mutex);
		if (m_thread.joinable()) {
			m_thread.join();
		}
	}

private:
	static constexpr int MAX_TRIES = 5;
	struct Known {
		int card = -1, tries = 0;
	};
#if defined(__linux__) && !defined(KYTY_TEST_DEVICE_CARD)
	// The cards whose playback runs now.
	static std::vector<int> Running() {
		std::vector<int> cards;
		std::error_code  ec;
		for (std::filesystem::directory_iterator it("/proc/asound", ec), end; !ec && it != end; it.increment(ec)) {
			const int card = NumberAfter(it->path().filename().string(), "card");
			if (card < 0) {
				continue;
			}
			std::ifstream status(it->path() / "pcm0p/sub0/status");
			std::string   line;
			if (std::getline(status, line) && line.find("RUNNING") != std::string::npos) {
				cards.push_back(card);
			}
		}
		return cards;
	}
	int CardOf(SDL_AudioDeviceID device) const {
		const auto          before = Running();
		const SDL_AudioSpec spec {SDL_AUDIO_F32, 4, 48000};
		auto*               stream = SDL_OpenAudioDeviceStream(device, &spec, nullptr, nullptr); // with nothing in it: silence
		int                 card   = -1;
		if (stream != nullptr && SDL_ResumeAudioStreamDevice(stream)) {
			for (int i = 0; i < 40 && card < 0 && !m_stop; i++) {
				SDL_Delay(10);
				int found = 0;
				for (const int c: Running()) {
					if (std::find(before.begin(), before.end(), c) == before.end()) {
						card = c;
						found++;
					}
				}
				if (found > 1) { // something else started as well: not told apart
					card = -1;
					break;
				}
			}
		}
		SDL_DestroyAudioStream(stream);
		return card;
	}
	void Look(const std::vector<SDL_AudioDeviceID>& devices) {
		for (const auto device: devices) {
			if (m_stop) {
				break;
			}
			const int       card = CardOf(device);
			std::lock_guard lock(m_mutex);
			auto&           known = m_cards[device];
			known.card            = card;
			known.tries++;
			LOGF("DualSenseHaptics: sound device %u is card %d%s\n", device, card, card < 0 ? " (not known)" : "");
		}
		std::lock_guard lock(m_mutex);
		m_next = SDL_GetTicks() + 6000; // a device that ran already is told apart once the sound server has let it go (5 s)
		m_busy = false;
	}
#endif
	std::mutex                         m_mutex, m_thread_mutex; // m_mutex: the members below
	std::map<SDL_AudioDeviceID, Known> m_cards;
	std::thread                        m_thread;
	[[maybe_unused]] bool              m_busy = false;
	[[maybe_unused]] uint64_t          m_next = 0;
	std::atomic<bool>                  m_stop {false};
};
DeviceCards g_device_cards;

void ApplyRumble(bool force = false) { // Caller holds g_mutex; no calls into Audio or Controller.
	SDL_LockJoysticks();
	if (auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(g_controller));
	    pad != nullptr) {
		const auto now   = SDL_GetTicks();
		const bool muted = g_haptics_until > now || g_rumble_until <= now;
		if (force && !muted) {
			// SDL caches motor strengths. Force a report after raw speaker routing changed the
			// controller's motor mode without changing that cache.
			(void)SDL_RumbleGamepad(pad, 0, 0, 0);
		}
		(void)SDL_RumbleGamepad(
		    pad, muted ? 0 : g_large_motor * 0x101U, muted ? 0 : g_small_motor * 0x101U,
		    g_rumble_until > now ? static_cast<uint32_t>(g_rumble_until - now) : 0);
	}
	SDL_UnlockJoysticks();
}

void SelectController(int controller) {
	if (g_controller != controller) {
		g_haptics_until = g_rumble_until = 0;
		ApplyRumble();
		g_controller  = controller;
		g_large_motor = g_small_motor = 0;
	}
}

bool RouteSpeaker(int controller, bool speaker) { // Caller holds g_mutex.
	// When speaker is true (no 3.5 mm headphones plugged in), route the right channel to the
	// internal speaker and mute the headphones with the values Linux uses (output report 0x02).
	// When false, leave the headphones unmuted without the internal speaker preamp.
	std::array<uint8_t, 38> report {};
	report[0] = 0x80; // Audio control valid
	if (speaker) {
		report[0] |= 0x20; // Speaker volume valid
		report[1]  = 0x80; // Audio control 2 valid
		report[5]  = 0x64; // Speaker volume
		report[7]  = 0x30; // Output path: right channel to the speaker, headphones muted
		report[37] = 0x02; // Speaker preamp +6 dB
	}
	bool routed = false;
	SDL_LockJoysticks();
	if (auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller)); pad != nullptr) {
		routed = SDL_SendGamepadEffect(pad, report.data(), static_cast<int>(report.size()));
	}
	SDL_UnlockJoysticks();
	if (routed && controller == g_controller) {
		ApplyRumble(true);
	}
	return routed;
}

bool SelectSpeaker(int controller, bool headphones = false) { // Caller holds g_mutex; -1 restores headphone routing.
	if (controller == -1) {
		if (g_speaker_controller != -1) {
			RouteSpeaker(g_speaker_controller, false);
		}
		g_speaker_controller      = -1;
		g_speaker_headphones      = false;
		g_speaker_headphone_check = 0;
		return true;
	}
	if (g_speaker_controller == controller && g_speaker_headphones == headphones) {
		g_speaker_headphone_check = SDL_GetTicks() + HEADPHONE_CHECK_MS;
		return true;
	}
	if (g_speaker_controller != -1 && g_speaker_controller != controller) {
		RouteSpeaker(g_speaker_controller, false);
	}
	if (!RouteSpeaker(controller, !headphones)) {
		g_speaker_controller      = -1;
		g_speaker_headphones      = false;
		g_speaker_headphone_check = 0;
		return false;
	}
	g_speaker_controller      = controller;
	g_speaker_headphones      = headphones;
	g_speaker_headphone_check = SDL_GetTicks() + HEADPHONE_CHECK_MS;
	return true;
}

void SDLCALL UpdateRumble(void*, SDL_AudioStream*, int, int) {
	Common::LockGuard lock(g_mutex);
	if (g_haptics_until != 0 && SDL_GetTicks() >= g_haptics_until) {
		g_haptics_until = 0;
		ApplyRumble();
	}
}

void UpdateBluetoothRumble() {
	UpdateRumble(nullptr, nullptr, 0, 0);
}

void CloseDevice(Stream* stream) {
	const bool had_device = stream->sdl != nullptr || stream->bluetooth != nullptr;
	if (stream->bluetooth != nullptr) {
		DualSenseBluetooth::Close(stream->bluetooth);
		stream->bluetooth = nullptr;
	}
	if (stream->sdl != nullptr) {
		// Destroy outside g_mutex: SDL waits for any running get callback.
		SDL_DestroyAudioStream(stream->sdl);
		stream->sdl = nullptr;
	}
	if (had_device) {
		Common::LockGuard lock(g_mutex);
		if (!stream->speaker && --g_haptics_streams == 0 && g_haptics_until != 0) {
			g_haptics_until = 0;
			ApplyRumble();
		}
		// Route back to the headphones once no speaker port plays on the controller.
		if (stream->speaker && --g_speaker_streams.at(stream->controller) == 0) {
			g_speaker_streams.erase(stream->controller);
			if (g_speaker_controller == stream->controller) {
				SelectSpeaker(-1);
			}
		}
	}
}

// Whether a gamepad instance is a DualSense. SDL_GetGamepadTypeForID looks the pad's GUID up in SDL's mapping table (string
// compares under the joystick lock): asked on every audio push that was ~2% of a core on the audio output thread, also with
// no pad behind the id. An instance id names one connection and SDL never hands it out again, so a pad SDL knows keeps its
// answer; an id with no pad yet is asked again after 2 s.
bool IsDualSenseId(int controller) {
	struct Known {
		bool     ps;
		uint64_t until;
	};
	static std::mutex                     mutex;
	static std::unordered_map<int, Known> known;
	const uint64_t                        now = SDL_GetTicks();
	std::lock_guard                       lock(mutex);
	if (const auto it = known.find(controller); it != known.end() && now < it->second.until) {
		return it->second.ps;
	}
	const auto id   = static_cast<SDL_JoystickID>(controller);
	const auto type = SDL_GetGamepadTypeForID(id);
	const bool ps   = type == SDL_GAMEPAD_TYPE_PS5;
	known[controller] = Known {ps, type != SDL_GAMEPAD_TYPE_UNKNOWN ? UINT64_MAX : now + 2000};
	return ps;
}

bool IsWireless(int controller) {
	SDL_LockJoysticks();
	auto*      pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller));
	const bool wireless =
	    pad != nullptr && SDL_GetGamepadConnectionState(pad) == SDL_JOYSTICK_CONNECTION_WIRELESS;
	SDL_UnlockJoysticks();
	return wireless;
}

// The wired DualSenses, and whether `controller` is one of them.
int WiredDualSenses(int controller, bool* found) {
	SDL_LockJoysticks();
	int   count  = 0;
	auto* pads   = SDL_GetGamepads(&count);
	int   number = 0;
	*found       = false;
	for (int i = 0; i < count; i++) {
		auto* candidate = SDL_GetGamepadFromID(pads[i]);
		if (candidate != nullptr && SDL_GetGamepadTypeForID(pads[i]) == SDL_GAMEPAD_TYPE_PS5 &&
		    SDL_GetGamepadConnectionState(candidate) == SDL_JOYSTICK_CONNECTION_WIRED) {
			number++;
			*found |= pads[i] == static_cast<SDL_JoystickID>(controller);
		}
	}
	SDL_free(pads);
	SDL_UnlockJoysticks();
	return number;
}

bool CanUseDevice(int controller) {
	bool found = false;
	(void)WiredDualSenses(controller, &found);
	return found;
}

// The sound device of this wired pad; 0: none, or it cannot be told from another pad's (yet: *pending).
SDL_AudioDeviceID FindDevice(int controller, bool* pending) {
	int                            count   = 0;
	auto*                          devices = SDL_GetAudioPlaybackDevices(&count);
	std::vector<SDL_AudioDeviceID> matches;
	for (int i = 0; i < count; i++) {
		const char*   name = SDL_GetAudioDeviceName(devices[i]);
		SDL_AudioSpec spec {};
		const bool is_dualsense_name =
		    name != nullptr &&
		    (SDL_strcasestr(name, "DualSense") != nullptr ||
		     SDL_strcasestr(name, "Wireless Controller") != nullptr);
		if (is_dualsense_name &&
		    SDL_GetAudioDeviceFormat(devices[i], &spec, nullptr) && spec.channels == 4) {
			matches.push_back(devices[i]);
		}
	}
	SDL_free(devices);
	*pending = false;
	if (matches.empty()) {
		return 0;
	}
	bool found = false;
	if (WiredDualSenses(controller, &found) == 1 && matches.size() == 1) {
		g_device_cards.Note(matches[0], controller);
		return matches[0];
	}
	// Several pads or several devices: only the one whose card is this pad's. Guessing could play on another player's pad.
	const int card = PadSoundCard(controller);
	return card < 0 ? 0 : g_device_cards.Find(matches, card, pending);
}

void RefreshDevice(Stream* stream, int controller, bool wireless) {
	if (stream->controller != controller || (wireless && stream->sdl != nullptr) ||
	    (!wireless && stream->bluetooth != nullptr)) {
		CloseDevice(stream);
		stream->controller = controller;
		stream->next_check = 0;
	}
	const auto now = SDL_GetTicks();
	if (stream->bluetooth != nullptr || now < stream->next_check) {
		return;
	}
	bool       pending = false;
	const auto device  = wireless ? 0 : FindDevice(controller, &pending);
	stream->next_check = now + (pending ? 100 : 2000);
	if (stream->device == device && stream->sdl != nullptr) {
		return;
	}
	CloseDevice(stream);
	stream->device = device;
	if (!wireless && device == 0) {
		return;
	}
	SDL_AudioStream*            sdl       = nullptr;
	DualSenseBluetooth::Stream* bluetooth = nullptr;
	bool                        ready;
	if (wireless) {
		bluetooth = DualSenseBluetooth::Open(stream->freq, stream->speaker, controller,
		                                     UpdateBluetoothRumble);
		ready     = bluetooth != nullptr;
	} else {
		const SDL_AudioSpec desired {SDL_AUDIO_F32, 4, static_cast<int>(stream->freq)};
		SDL_AudioSpec       actual {};
		sdl   = SDL_OpenAudioDeviceStream(device, &desired, UpdateRumble, nullptr);
		ready = sdl != nullptr &&
		        SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(sdl), &actual, nullptr) &&
		        actual.channels == 4 && SDL_ResumeAudioStreamDevice(sdl);
	}
	if (ready) {
		const bool headphones = stream->speaker && !wireless && HeadphonesConnected(controller);
		Common::LockGuard lock(g_mutex);
		if (stream->speaker) {
			ready = SelectSpeaker(controller, headphones);
			if (ready) {
				g_speaker_streams[controller]++;
			}
		} else {
			g_haptics_streams++;
		}
	}
	if (ready) {
		stream->sdl       = sdl;
		stream->bluetooth = bluetooth;
		if (!wireless) {
			LOGF("DualSenseHaptics: playing on '%s'\n", SDL_GetAudioDeviceName(device));
		}
	} else {
		DualSenseBluetooth::Close(bluetooth);
		SDL_DestroyAudioStream(sdl);
		if (!wireless) {
			LOGF("DualSenseHaptics: cannot open quad output: %s\n", SDL_GetError());
		}
	}
}

uint64_t QueueUsbAudio(Stream* stream, uint32_t frames) {
	auto      queued = std::max(0, SDL_GetAudioStreamQueued(stream->sdl));
	const int bytes  = static_cast<int>(frames * FRAME_BYTES);
	const int max_bytes =
	    static_cast<int>(static_cast<uint64_t>(stream->freq) * FRAME_BYTES * MAX_QUEUE_MS / 1000);
	if (queued + bytes > max_bytes) {
		// Keep the newest sound after a brief device stall. Clearing the entire
		// stream produces a gap that is much longer than one audio block.
		SDL_AudioSpec              target {};
		std::array<uint8_t, 16384> discarded {};
		if (SDL_GetAudioStreamFormat(stream->sdl, nullptr, &target)) {
			const int frame_bytes = SDL_AUDIO_FRAMESIZE(target);
			if (frame_bytes > 0) {
				const int chunk_frames =
				    std::min<int>(static_cast<int>(discarded.size()) / frame_bytes,
				                  static_cast<int>((static_cast<uint64_t>(frames) * target.freq +
				                                    stream->freq - 1) /
				                                   stream->freq));
				while (queued + bytes > max_bytes && chunk_frames > 0 &&
				       SDL_GetAudioStreamData(stream->sdl, discarded.data(),
				                              chunk_frames * frame_bytes) > 0) {
					queued = std::max(0, SDL_GetAudioStreamQueued(stream->sdl));
				}
			}
		}
		if (queued + bytes > max_bytes) {
			SDL_ClearAudioStream(stream->sdl);
			queued = 0;
		}
	}
	if (!SDL_PutAudioStreamData(stream->sdl, stream->buffer.data(), bytes)) {
		return 0;
	}
	return static_cast<uint64_t>(queued + bytes) * 1000000 / (stream->freq * FRAME_BYTES);
}

} // namespace

Stream* Open(uint32_t freq, bool speaker) {
	if (freq == 0 || !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
		return nullptr;
	}
	return new Stream {.freq = freq, .speaker = speaker};
}

void Close(Stream* stream) {
	if (stream != nullptr) {
		CloseDevice(stream);
		delete stream;
		SDL_QuitSubSystem(SDL_INIT_AUDIO);
	}
}

bool UsesBluetooth(const Stream* stream) {
	return stream != nullptr && stream->bluetooth != nullptr;
}

uint64_t Queue(Stream* stream, int controller, const void* data, uint32_t frames, uint32_t channels,
               bool is_float, const int* volume, float gain, const float* gains) {
	if (stream == nullptr || data == nullptr || frames == 0 || channels == 0 || volume == nullptr) {
		return 0;
	}
	const auto max_frames =
	    static_cast<uint32_t>(static_cast<uint64_t>(stream->freq) * MAX_QUEUE_MS / 1000);
	const auto first_frame = frames > max_frames ? frames - max_frames : 0;
	frames -= first_frame;
	if (frames == 0) {
		return 0;
	}
	if (!stream->speaker && controller == Controller::GetActiveControllerId() && Controller::HeadsetPadsInUse()) {
		// The headset's controllers take vibrations of a strength and a frequency, no sound: each piece of it becomes one a hand.
		auto& piece = stream->shaped;
		piece.resize(static_cast<size_t>(frames) * 2);
		for (uint32_t frame = 0; frame < frames; frame++) {
			for (uint32_t ch = 0; ch < 2; ch++) {
				const auto src_ch = channels == 1 ? 0 : ch;
				const auto index  = (static_cast<size_t>(first_frame) + frame) * channels + src_ch;
				piece[static_cast<size_t>(frame) * 2 + ch] = (is_float ? static_cast<const float*>(data)[index] : static_cast<const int16_t*>(data)[index] / 32768.0f) *
				                                            (volume[src_ch] / 32768.0f) * gain * (gains != nullptr ? gains[src_ch] : 1.0f);
			}
		}
		// KYTY_VR_HAPTICS_DUMP=<file>: the haptic sound as it came, 32 bit float stereo (test).
		static FILE* const dump = [] {
			const char* path = SDL_getenv("KYTY_VR_HAPTICS_DUMP");
			return path != nullptr && path[0] != '\0' ? std::fopen(path, "wb") : nullptr;
		}();
		if (dump != nullptr) {
			(void)std::fwrite(piece.data(), sizeof(float), piece.size(), dump);
			(void)std::fflush(dump);
		}
		const auto left  = stream->shapers[0].Add(piece.data(), frames, 2, static_cast<float>(stream->freq));
		const auto right = stream->shapers[1].Add(piece.data() + 1, frames, 2, static_cast<float>(stream->freq));
		Vr::OpenXrVibrateSound({left.strength, left.hz}, {right.strength, right.hz});
		gain = 0.0f; // the machine's own pad lies on the table: it gets silence, and the title its usual pace
	}
	const bool is_dualsense = IsDualSenseId(controller);
	// The DualSense backend drives one pad, player 1's. Another player's DualSense gets no haptic audio (a vibration port
	// plays nowhere, a speaker port on the main output); before, it played on player 1's pad. Steam Controllers (2026)
	// and the rumble of other pads follow their own player.
	if (is_dualsense && controller != Controller::GetActiveControllerId()) {
		return 0;
	}
	const bool bt_motors = is_dualsense && BluetoothHapticsOff() && IsWireless(controller);
	if (bt_motors && !stream->motor_logged) {
		stream->motor_logged = true;
		LOGF("DualSenseHaptics: Bluetooth haptic audio off (KYTY_DUALSENSE_BT_HAPTICS=0), %s\n",
		     stream->speaker ? "speaker muted" : "rumble motors instead");
	}
	if (bt_motors && stream->speaker) {
		CloseDevice(stream);
		stream->next_check = 0;
		return 0;
	}
	// A Steam Controller (2026) (KYTY_STEAM_GRIP_HAPTICS=1, guarded by its USB ids): the haptics play on its grips.
	// With the grip speaker on (pad menu or KYTY_STEAM_GRIP_SPEAKER=1) the pad speaker port does too, mixed in (else it
	// plays on the main output).
	if ((!stream->speaker || SteamGrip::SpeakerEnabled(controller)) && !is_dualsense && SteamGrip::Claims(controller)) {
		CloseDevice(stream);
		stream->next_check = 0;
		stream->buffer.assign(static_cast<size_t>(frames) * 2, 0.0f);
		for (uint32_t frame = 0; frame < frames; frame++) {
			for (uint32_t ch = 0; ch < 2; ch++) {
				const auto src_ch = channels == 1 ? 0 : ch;
				const auto index  = (static_cast<size_t>(first_frame) + frame) * channels + src_ch;
				float      value  = is_float ? static_cast<const float*>(data)[index]
				                             : static_cast<const int16_t*>(data)[index] / 32768.0f;
				stream->stat.raw_sq[ch] += static_cast<double>(value) * value;
				value *= volume[src_ch] / 32768.0f * gain * (gains != nullptr ? gains[src_ch] : 1.0f);
				stream->stat.out_sq[ch] += static_cast<double>(value) * value;
				stream->buffer[static_cast<size_t>(frame) * 2 + ch] = value;
			}
		}
		const uint64_t queued_us =
		    SteamGrip::Queue(controller, stream->buffer.data(), frames, stream->freq, stream->speaker);
		if (queued_us != 0) {
			stream->stat.blocks++;
			stream->stat.frames += frames;
			stream->stat.channels  = channels;
			stream->stat.volume[0] = volume[0];
			stream->stat.volume[1] = volume[channels > 1 ? 1 : 0];
			stream->stat.gain[0]   = gains != nullptr ? gains[0] : 1.0f;
			stream->stat.gain[1]   = gains != nullptr ? gains[channels > 1 ? 1 : 0] : 1.0f;
			stream->stat.scale     = gain;
			StatLine(stream, controller, false);
			return queued_us;
		}
	}
	if (!stream->speaker && (!is_dualsense || bt_motors)) {
		CloseDevice(stream);
		stream->next_check = 0;
		if (!is_dualsense && HapticRumbleOff()) {
			return static_cast<uint64_t>(frames) * 1000000 / stream->freq;
		}
		// Non-DualSense pads have no haptic audio path: approximate it with the rumble motors.
		float peak[2] = {0.0f, 0.0f};
		for (uint32_t frame = 0; frame < frames; frame++) {
			for (uint32_t ch = 0; ch < 2; ch++) {
				const auto src_ch = channels == 1 ? 0 : ch;
				const auto index  = (static_cast<size_t>(first_frame) + frame) * channels + src_ch;
				float      value  = is_float ? static_cast<const float*>(data)[index]
				                             : static_cast<const int16_t*>(data)[index] / 32768.0f;
				value *= volume[src_ch] / 32768.0f * gain * (gains != nullptr ? gains[src_ch] : 1.0f);
				peak[ch] = std::max(peak[ch], std::fabs(value));
			}
		}
		const bool wireless = IsWireless(controller);
		const auto to_motor = [wireless](float v) {
			const float level = std::clamp(v * 2.0f, 0.0f, 1.0f);
			if (wireless) {
				constexpr float steps = MOTOR_LEVELS - 1;
				return static_cast<uint16_t>(std::round(level * steps) / steps * 65535.0f);
			}
			return static_cast<uint16_t>(level * 65535.0f);
		};
		const uint16_t low  = to_motor(peak[0]);
		const uint16_t high = to_motor(peak[1]);
		{
			// Nonzero values at most every MOTOR_MIN_MS (the newest block wins); one zero when it goes silent. A rumble
			// request per audio block (~200 a second) was more than an Xbox pad over Bluetooth takes: the requests
			// queued up and played on after the title had closed (issue #18).
			const auto now    = SDL_GetTicks();
			const bool silent = low == 0 && high == 0;
			const bool was_on = stream->motor_low != 0 || stream->motor_high != 0;
			if (silent ? !was_on : now - stream->motor_ms < (wireless ? MOTOR_MIN_MS_WIRELESS : MOTOR_MIN_MS)) {
				return static_cast<uint64_t>(frames) * 1000000 / stream->freq;
			}
			stream->motor_low  = low;
			stream->motor_high = high;
			stream->motor_ms   = now;
		}
		SDL_LockJoysticks();
		if (auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller));
		    pad != nullptr) {
			(void) SDL_RumbleGamepad(pad, low, high, 150);
		}
		SDL_UnlockJoysticks();
		return static_cast<uint64_t>(frames) * 1000000 / stream->freq;
	}
	const bool wireless = IsWireless(controller);
	if (!wireless && !CanUseDevice(controller)) {
		CloseDevice(stream);
		stream->next_check = 0; // Look for the device as soon as a DualSense is active again.
		return 0;
	}
	RefreshDevice(stream, controller, wireless);
	if (stream->sdl == nullptr && stream->bluetooth == nullptr) {
		return 0;
	}
	if (stream->speaker) {
		bool need_check = false;
		{
			Common::LockGuard lock(g_mutex);
			need_check = g_speaker_controller != controller || SDL_GetTicks() >= g_speaker_headphone_check;
		}
		bool routed = true;
		if (need_check) {
			const bool headphones = !wireless && HeadphonesConnected(controller);
			Common::LockGuard lock(g_mutex);
			routed = SelectSpeaker(controller, headphones);
		}
		if (!routed) {
			CloseDevice(stream);
			return 0;
		}
	}
	const uint32_t output_channels = wireless ? 2 : 4;
	const uint32_t channel_offset  = wireless || stream->speaker ? 0 : 2;
	stream->buffer.assign(static_cast<size_t>(frames) * output_channels, 0.0f);
	bool  audible = false;
	float peak[2] = {0.0f, 0.0f};
	for (uint32_t frame = 0; frame < frames; frame++) {
		for (uint32_t ch = 0; ch < 2; ch++) {
			const auto src_ch = channels == 1 ? 0 : ch;
			const auto index  = (static_cast<size_t>(first_frame) + frame) * channels + src_ch;
			float      value  = is_float ? static_cast<const float*>(data)[index]
			                             : static_cast<const int16_t*>(data)[index] / 32768.0f;
			stream->stat.raw_sq[ch] += static_cast<double>(value) * value;
			value *= volume[src_ch] / 32768.0f * gain * (gains != nullptr ? gains[src_ch] : 1.0f);
			stream->stat.out_sq[ch] += static_cast<double>(value) * value;
			// USB places the speaker in front and the actuators in back; Bluetooth takes stereo.
			stream->buffer[static_cast<size_t>(frame) * output_channels + ch + channel_offset] =
			    value;
			if (std::isfinite(value)) {
				peak[ch] = std::max(peak[ch], std::fabs(value));
			}
			audible |= std::isfinite(value) && std::fabs(value) > 1.0f / 1024;
		}
	}
	// The DualSense has one mono speaker, fed from the right channel of the speaker pair (RouteSpeaker). Titles fill
	// a stereo speaker port differently: some write their phone and police scanner audio to the left side only and
	// leave the right one silent, so the speaker stayed mute. A block whose right side is silent while the left one is
	// not plays the left one on both; a title that feeds the right side is unchanged.
	constexpr float kSilent = 1.0f / 65536;
	if (stream->speaker && peak[1] <= kSilent && peak[0] > kSilent) {
		for (uint32_t frame = 0; frame < frames; frame++) {
			float* out = &stream->buffer[static_cast<size_t>(frame) * output_channels];
			out[1]     = out[0];
		}
		stream->stat.left_to_right++;
	}
	stream->stat.blocks++;
	stream->stat.frames += frames;
	stream->stat.channels  = channels;
	stream->stat.volume[0] = volume[0];
	stream->stat.volume[1] = volume[channels > 1 ? 1 : 0];
	stream->stat.gain[0]   = gains != nullptr ? gains[0] : 1.0f;
	stream->stat.gain[1]   = gains != nullptr ? gains[channels > 1 ? 1 : 0] : 1.0f;
	stream->stat.scale     = gain;
	StatLine(stream, controller, wireless);
	const auto queued_us =
	    wireless ? DualSenseBluetooth::Queue(stream->bluetooth, stream->buffer.data(), frames)
	             : QueueUsbAudio(stream, frames);
	if (queued_us == 0) {
		CloseDevice(stream);
		stream->next_check = SDL_GetTicks() + 2000;
		return 0;
	}
	if (audible && !stream->speaker) {
		Common::LockGuard lock(g_mutex);
		SelectController(controller);
		const auto now      = SDL_GetTicks();
		const bool starting = g_haptics_until <= now;
		g_haptics_until =
		    std::max(g_haptics_until, now + std::max<uint64_t>(queued_us / 1000, 250));
		if (starting) {
			ApplyRumble();
		}
	}
	return queued_us;
}

bool SetVibration(int controller, uint8_t large_motor, uint8_t small_motor, uint32_t duration_ms) {
	if (!IsDualSenseId(controller)) {
		// The grips of a Steam Controller (2026) play the haptics: its rumble would fight them meanwhile.
		return SteamGrip::Busy(controller);
	}
	Common::LockGuard lock(g_mutex);
	SelectController(controller);
	g_large_motor  = large_motor;
	g_small_motor  = small_motor;
	g_rumble_until = SDL_GetTicks() + duration_ms;
	ApplyRumble();
	return true;
}

void Shutdown() {
	SteamGrip::Shutdown();
	DualSenseBluetooth::Shutdown();
	g_device_cards.Stop();
	Common::LockGuard lock(g_mutex);
	SelectController(-1);
	SelectSpeaker(-1);
}

} // namespace Libs::Controller::DualSenseHaptics
