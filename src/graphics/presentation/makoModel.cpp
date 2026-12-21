#include "graphics/presentation/makoModel.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <spawn.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace Libs::Graphics::MakoModel {

namespace {

namespace fs = std::filesystem;

fs::path ProgramDir() {
	std::error_code ec;
	const fs::path  exe = fs::read_symlink("/proc/self/exe", ec);
	return ec ? fs::path() : exe.parent_path();
}

fs::path Home() {
	const char* h = std::getenv("HOME");
	return h != nullptr ? fs::path(h) : fs::path();
}

fs::path Share() {
	const char* x = std::getenv("XDG_DATA_HOME");
	return (x != nullptr && x[0] == '/' ? fs::path(x) : Home() / ".local/share") / "KytyPS5-Native";
}

fs::path Helper() { return ProgramDir() / "decky" / "KytyPS5-Native" / "kytyps5_mako.py"; }
fs::path ResultFile(What w = What::Model) { return Share() / (w == What::Program ? "mako-program.result" : "mako-model.result"); }
const char* Name(What w) { return w == What::Program ? "program" : "model"; }
int         Ix(What w) { return w == What::Program ? 1 : 0; }
fs::path LogFile() { return Share() / "mako-model.log"; }

std::optional<std::string> ReadLine(const fs::path& p) {
	std::ifstream f(p, std::ios::binary);
	if (!f) return std::nullopt;
	std::string line;
	std::getline(f, line);
	while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
	return line;
}

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::mutex            g_mutex;
Status                g_status[2];
uint64_t              g_read_ns[2] {};
std::atomic<pid_t>    g_pid {0}; // the helper while it runs (0: none)
std::atomic<int>      g_what {0}; // which download it is (Ix)
std::atomic<uint64_t> g_revision {0};
std::atomic<int>      g_installed {-1}; // -1: check again
std::atomic<bool>     g_started[2] {}; // a download of that kind was started from this Kyty

void Changed() {
	{
		std::scoped_lock lock(g_mutex);
		g_read_ns[0] = g_read_ns[1] = 0;
	}
	g_installed.store(-1);
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

Status Read(What w) {
	const fs::path result = ResultFile(w);
	const auto     line   = ReadLine(result);
	if (!line) return {};
	Status      s = ParseLine(*line);
	s.here        = g_started[Ix(w)].load();
	struct stat st {};
	const bool  have = ::stat(result.c_str(), &st) == 0;
	if (s.job == Job::Running && (g_pid.load() == 0 || g_what.load() != Ix(w))) {
		s.job = Job::Stopped; // (a helper of an earlier start, or one that ended without a result)
	}
	if (s.job == Job::Done || s.job == Job::Failed || s.job == Job::Stopped) {
		if (!have || std::time(nullptr) - st.st_mtime > 24 * 3600) return {};
		char    hm[8] {};
		std::tm tm {};
		if (localtime_r(&st.st_mtime, &tm) != nullptr) std::strftime(hm, sizeof(hm), "%H:%M", &tm);
		s.time = hm;
	}
	return s;
}

// While the helper runs: the status file every 0.1 s, the menu drawn again when it changes; then once more after it
// ended (its last line). 5 minutes at most.
void Watch(pid_t pid, What w) {
	std::thread([pid, w] {
		const fs::path result = ResultFile(w);
		std::string    last   = ReadLine(result).value_or("");
		for (int i = 0; i < 3000; i++) { // (the program is 24 MB: minutes on a slow line)
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			int        st   = 0;
			const bool gone = ::waitpid(pid, &st, WNOHANG) == pid;
			if (gone) g_pid.store(0);
			const std::string now = ReadLine(result).value_or("");
			if (now != last || gone) {
				last = now;
				Changed();
			}
			if (gone) {
				std::fprintf(stderr, "game menu: MAKO FG %s download ended: %s\n", Name(w), now.c_str());
				return;
			}
		}
		std::fprintf(stderr, "game menu: MAKO FG %s download still running after 5 minutes; the menu stops following it\n", Name(w));
	}).detach();
}

bool WriteLine(const fs::path& p, const std::string& line) {
	std::error_code ec;
	fs::create_directories(p.parent_path(), ec);
	const fs::path tmp = p.string() + ".tmp";
	{
		std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
		if (!f) return false;
		f << line << "\n";
		if (!f) return false;
	}
	fs::rename(tmp, p, ec);
	return !ec;
}

} // namespace

bool Available() {
	static const bool available = [] {
		std::error_code ec;
		return fs::exists(Helper(), ec);
	}();
	return available;
}

std::string Dir() {
	return (Share() / "mako-fg" / "model").string();
}

std::string ProgramFolder() {
	return (Share() / "mako-fg" / "program").string();
}

std::string HostPath() {
	if (const char* h = std::getenv("KYTY_MAKO_FG_HOST"); h != nullptr && h[0] != '\0') return h;
	const std::string p = (Share() / "mako-fg" / "program" / "mako-fg-host").string();
	return ::access(p.c_str(), X_OK) == 0 ? p : std::string();
}

std::string HostPackage() {
	if (const char* p = std::getenv("KYTY_MAKO_FG_PACKAGE"); p != nullptr && p[0] != '\0') return p;
	if (const char* h = std::getenv("KYTY_MAKO_FG_HOST"); h != nullptr && h[0] != '\0') return {};
	const fs::path d = Share() / "mako-fg" / "program";
	return ::access((d / "mako-fg-host").c_str(), X_OK) == 0 ? (d / "model").string() : std::string();
}

bool Installed() {
	int v = g_installed.load();
	if (v < 0) {
		std::error_code ec;
		const fs::path  d = Dir();
		v                 = fs::exists(d / "weights.bin", ec) && fs::exists(d / "transport.spv", ec) ? 1 : 0;
		g_installed.store(v);
	}
	return v == 1;
}

Status Get(What w) {
	const int i = Ix(w);
	{
		std::scoped_lock lock(g_mutex);
		if (g_read_ns[i] != 0 && NowNs() - g_read_ns[i] < 250000000ull) return g_status[i];
	}
	Status s = Read(w); // (outside the lock: a file read)
	std::scoped_lock lock(g_mutex);
	g_status[i]  = s;
	g_read_ns[i] = NowNs();
	return s;
}

bool Start(What w) {
	if (!Available() || g_pid.load() != 0) return false;
	const fs::path share = Share();
	std::error_code ec;
	fs::create_directories(share, ec);
	const fs::path log = LogFile();
	if (fs::file_size(log, ec) > 256u * 1024u && !ec) fs::remove(log, ec);
	WriteLine(ResultFile(w), "running 0 " + std::to_string(w == What::Program ? kProgramBytes : kBytes) + " -");
	// The game's preloads and library path are not the system Python's.
	static const char* kScript =
	    "unset LD_LIBRARY_PATH LD_PRELOAD PYTHONHOME PYTHONPATH\n"
	    "exec python3 \"$1\" install --what \"$5\" --dir \"$2\" --status \"$3\" --accepted-in \"KytyPS5-Native's in-game menu\" </dev/null >>\"$4\" 2>&1\n";
	const std::string helper = Helper().string();
	const std::string dir    = w == What::Program ? ProgramFolder() : Dir();
	const std::string result = ResultFile(w).string();
	const std::string log_s  = log.string();
	std::vector<char*> argv  = {const_cast<char*>("sh"), const_cast<char*>("-c"), const_cast<char*>(kScript), const_cast<char*>("sh"),
	                            const_cast<char*>(helper.c_str()), const_cast<char*>(dir.c_str()), const_cast<char*>(result.c_str()),
	                            const_cast<char*>(log_s.c_str()), const_cast<char*>(Name(w)), nullptr};
	pid_t pid = 0;
	if (posix_spawn(&pid, "/bin/sh", nullptr, nullptr, argv.data(), environ) != 0) {
		WriteLine(ResultFile(w), "error could not start kytyps5_mako.py");
		Changed();
		return false;
	}
	g_what.store(Ix(w));
	g_pid.store(pid);
	g_started[Ix(w)].store(true);
	std::fprintf(stderr, "game menu: MAKO FG %s download started (licence accepted in the menu; %s into %s)\n", Name(w), helper.c_str(), dir.c_str());
	Changed();
	Watch(pid, w);
	return true;
}

bool Cancel() {
	const pid_t pid = g_pid.load();
	if (pid <= 0) return false;
	std::fprintf(stderr, "game menu: MAKO FG download cancelled\n");
	return ::kill(pid, SIGTERM) == 0; // (sh exec'd python3: the same pid)
}

uint64_t Revision() noexcept {
	return g_revision.load(std::memory_order_acquire);
}

} // namespace Libs::Graphics::MakoModel
