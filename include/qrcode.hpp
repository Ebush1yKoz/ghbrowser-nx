#pragma once
#include <SDL2/SDL.h>
#include <string>
#include <vector>

struct QrMatrix {
    int size = 0;
    std::vector<uint8_t> modules; // size * size, 1 = dark, 0 = light
    bool get(int x, int y) const {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[y * size + x] != 0;
    }
};

// Encodes text/URL (up to ~190 bytes, ISO/IEC 18004 Byte Mode, ECC Level L) into a QR matrix.
bool encodeQrCode(const std::string& text, QrMatrix& out);

// Creates a crisp SDL_Texture with quiet zone for displaying on screen. Caller destroys texture.
SDL_Texture* createQrTexture(SDL_Renderer* ren, const std::string& text, int targetPx, int& outPx);
