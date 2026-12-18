#include "graphics/presentation/progressScreen.h"

#include "graphics/presentation/exitVideo.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <unistd.h>

namespace Libs::Graphics {

namespace {

struct Status {
	bool        present = false;
	int         percent = -1; // -1: no percentage yet
	std::string state   = "running";
	std::string title;
	std::string text;
	std::string note;
};

// KEY=VALUE lines, rewritten whole by the writer (a rename), so a read never sees half a file.
Status ReadStatus(const char* path) {
	Status        s;
	std::ifstream in(path);
	if (!in) {
		return s;
	}
	s.present = true;
	for (std::string line; std::getline(in, line);) {
		const auto eq = line.find('=');
		if (eq == std::string::npos) {
			continue;
		}
		const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
		if (key == "percent") {
			s.percent = std::clamp(std::atoi(value.c_str()), -1, 100);
		} else if (key == "state") {
			s.state = value;
		} else if (key == "title") {
			s.title = value;
		} else if (key == "text") {
			s.text = value;
		} else if (key == "note") {
			s.note = value;
		}
	}
	return s;
}

// SDL's debug font has ASCII only.
std::string Ascii(const std::string& text) {
	std::string out;
	for (const unsigned char c: text) {
		out += c >= 0x20 && c < 0x7f ? static_cast<char>(c) : (c >= 0x80 && c < 0xc0 ? '\0' : '?');
	}
	out.erase(std::remove(out.begin(), out.end(), '\0'), out.end());
	return out;
}

void Text(SDL_Renderer* r, float x, float y, float scale, const std::string& text, bool center, float width) {
	const std::string s = Ascii(text);
	SDL_SetRenderScale(r, scale, scale);
	const float w = static_cast<float>(s.size()) * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE * scale;
	const float px = center ? (width - w) / 2 : x;
	SDL_RenderDebugText(r, px / scale, y / scale, s.c_str());
	SDL_SetRenderScale(r, 1, 1);
}

} // namespace

// A full-screen window that shows a one-time setup's progress before a game, so nobody looks at a black screen: the
// launch wrapper writes the status file (title=, text=, note=, percent=, state=running|done|failed). It closes on
// done, a few seconds after failed (the game starts either way), when the file goes away, or when the wrapper ends.
// No input is needed.
int ShowProgressScreen(const char* status_path) {
	if (!SDL_Init(SDL_INIT_VIDEO)) {
		std::fprintf(stderr, "progress screen: SDL_Init failed: %s\n", SDL_GetError());
		return 1;
	}
	SDL_Window* window = SDL_CreateWindow("KytyPS5-Native setup", 1280, 720, SDL_WINDOW_FULLSCREEN);
	if (window != nullptr) MarkGamescopeWindow(window);
	// Vulkan, as the game and the videos: under gamescope with Steam unloaded an OpenGL window stays black.
	SDL_Renderer* renderer = window != nullptr ? SDL_CreateRenderer(window, "vulkan") : nullptr;
	if (renderer == nullptr && window != nullptr) {
		renderer = SDL_CreateRenderer(window, nullptr);
	}
	if (renderer == nullptr) {
		std::fprintf(stderr, "progress screen: no renderer: %s\n", SDL_GetError());
		SDL_DestroyWindow(window);
		SDL_Quit();
		return 1;
	}
	SDL_HideCursor();
	SDL_SetRenderVSync(renderer, 1);

	const pid_t parent     = getppid();
	uint64_t    missing_ns = 0, failed_ns = 0;
	bool        quit       = false;
	Status      status;
	uint64_t    last_read = 0;
	while (!quit) {
		for (SDL_Event event; SDL_PollEvent(&event);) {
			if (event.type == SDL_EVENT_QUIT) {
				quit = true;
			}
		}
		const uint64_t now = SDL_GetTicksNS();
		if (now - last_read > 100'000'000) {
			last_read = now;
			status    = ReadStatus(status_path);
			if (!status.present) {
				missing_ns = missing_ns == 0 ? now : missing_ns;
				if (now - missing_ns > 2'000'000'000) {
					break;
				}
			} else {
				missing_ns = 0;
			}
			if (status.state == "done" || getppid() != parent) {
				break;
			}
			if (status.state == "failed") {
				failed_ns = failed_ns == 0 ? now : failed_ns;
				if (now - failed_ns > 5'000'000'000) {
					break;
				}
			}
		}

		int w = 0, h = 0;
		SDL_GetRenderOutputSize(renderer, &w, &h);
		const float fw = static_cast<float>(w), fh = static_cast<float>(h);
		const float unit = std::max(1.0f, std::floor(fh / 540.0f)); // 2 at 1080p, 4 at 2160p
		SDL_SetRenderDrawColor(renderer, 16, 20, 26, 255);
		SDL_RenderClear(renderer);

		SDL_SetRenderDrawColor(renderer, 235, 238, 242, 255);
		Text(renderer, 0, fh * 0.30f, unit * 2, status.title.empty() ? "KytyPS5-Native" : status.title, true, fw);
		SDL_SetRenderDrawColor(renderer, 180, 188, 198, 255);
		Text(renderer, 0, fh * 0.30f + unit * 40, unit, status.text, true, fw);

		// The bar: a percentage when the setup gives one, else a block that moves (still working).
		const float bar_w = fw * 0.5f, bar_h = unit * 10, bar_x = (fw - bar_w) / 2, bar_y = fh * 0.50f;
		SDL_SetRenderDrawColor(renderer, 50, 58, 70, 255);
		const SDL_FRect back {bar_x, bar_y, bar_w, bar_h};
		SDL_RenderFillRect(renderer, &back);
		if (status.state == "failed") {
			SDL_SetRenderDrawColor(renderer, 200, 80, 70, 255);
			SDL_RenderFillRect(renderer, &back);
		} else if (status.percent >= 0) {
			SDL_SetRenderDrawColor(renderer, 70, 150, 230, 255);
			const SDL_FRect fill {bar_x, bar_y, bar_w * static_cast<float>(status.percent) / 100.0f, bar_h};
			SDL_RenderFillRect(renderer, &fill);
			Text(renderer, 0, bar_y + bar_h + unit * 8, unit, std::to_string(status.percent) + "%", true, fw);
		} else {
			SDL_SetRenderDrawColor(renderer, 70, 150, 230, 255);
			const float     t = static_cast<float>((now / 1'000'000) % 2000) / 2000.0f;
			const SDL_FRect fill {bar_x + (bar_w * 0.8f) * (t < 0.5f ? t * 2 : 2 - t * 2), bar_y, bar_w * 0.2f, bar_h};
			SDL_RenderFillRect(renderer, &fill);
		}

		SDL_SetRenderDrawColor(renderer, 140, 148, 160, 255);
		Text(renderer, 0, fh * 0.62f, unit, status.note, true, fw);
		SDL_RenderPresent(renderer);
	}

	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
	return 0;
}

} // namespace Libs::Graphics
