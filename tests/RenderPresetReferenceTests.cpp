#include "graphics/native_gpu/upscaler/titleProfile.h"

#include <iostream>

int main(int argc, char** argv) {
    if (argc < 3 || argc % 2 == 0) return 2;
    for (int i = 1; i < argc; i += 2) {
        const int expected = std::atoi(argv[i + 1]);
        const int actual = NativeUpscaler::Profiles::StartupPresetReferenceHeight(argv[i]);
        if (actual != expected) {
            std::cerr << argv[i] << ": expected " << expected << ", got " << actual << '\n';
            return 1;
        }
    }
    std::cout << "Render preset reference tests passed (" << (argc - 1) / 2 << " plans)\n";
    return 0;
}
