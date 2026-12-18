#include "common/liveFlags.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

using namespace std::chrono_literals;

static Common::Live::Int demote("KYTY_AMM_DEMOTE", 1);
static Common::Live::Int direct("KYTY_APR_DIRECT", 0);
static Common::Live::Int pack("KYTY_AMM_RESIDENT_PACK", 1);

static Common::Live::Int flush("KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH", 0);

static bool WaitFor(int d, int p) {
    for (int i = 0; i < 80; ++i) {
        if (demote.Get() == d && pack.Get() == p) return true;
        std::this_thread::sleep_for(25ms);
    }
    return false;
}

static void Replace(const std::filesystem::path& path, const char* text) {
    auto temp = path;
    temp += ".tmp";
    { std::ofstream out(temp); out << text; }
    std::filesystem::rename(temp, path);
}

int main() {
    const char* root = std::getenv("KYTYPS5_CONFIG_ROOT");
    if (!root) return 2;
    const auto path = std::filesystem::path(root) / "live";
    if (std::getenv("KYTYPS5_SAFE_LAUNCH")) {
        Replace(path, "KYTY_AMM_DEMOTE=1\nKYTY_AMM_RESIDENT_PACK=0\n");
        std::this_thread::sleep_for(350ms);
        if (!WaitFor(0, 1)) return 3;
        std::this_thread::sleep_for(350ms);
        if (demote.Get() != 0 || pack.Get() != 1) return 4;
        std::cout << "Live AMM safe launch: passed\n";
        return 0;
    }
    if (!WaitFor(0, 1)) return 5;
    Replace(path, "KYTY_AMM_DEMOTE=1\nKYTY_AMM_RESIDENT_PACK=0\n");
    if (!WaitFor(1, 0)) return 6;
    Replace(path, "KYTY_AMM_DEMOTE=invalid\nKYTY_AMM_RESIDENT_PACK=2\n");
    if (!WaitFor(0, 1)) return 7;
    Replace(path, "KYTY_AMM_DEMOTE=1 # comment\nKYTY_AMM_RESIDENT_PACK=0\nKYTY_APR_DIRECT=2\nKYTY_NATIVE_GPU_STREAM_LIVE_FLUSH=2\n");
    if (!WaitFor(1, 0) || direct.Get() != 2 || flush.Get() != 2) return 8;
    std::filesystem::remove(path);
    if (!WaitFor(0, 1) || direct.Get() != 0 || flush.Get() != 0) return 9;
    std::cout << "Live AMM changes, validation, fallback: passed\n";
    return 0;
}
