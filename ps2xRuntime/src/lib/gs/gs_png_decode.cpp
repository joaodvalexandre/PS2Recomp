// MKSM: PNG decoding for the texture replacements (gs_parallel_backend.cpp), through raylib's stb_image. A file of its
// own: raylib.h and windows.h (which the backend includes) cannot share a translation unit. Safe on a worker thread:
// no window or GPU call, and nothing logged on success.

#include "raylib.h"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

bool ps2xDecodePngRgba8(const std::string &path, std::vector<uint8_t> &pixels, uint32_t &width, uint32_t &height)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        return false;
    const std::streamoff size = file.tellg();
    if (size <= 0 || size > (std::streamoff(1) << 30))
        return false;
    std::vector<unsigned char> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(bytes.data()), size))
        return false;
    Image image = LoadImageFromMemory(".png", bytes.data(), int(bytes.size()));
    if (!image.data)
        return false;
    if (image.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    bool ok = image.data && image.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 && image.width > 0 && image.height > 0;
    if (ok)
    {
        width = uint32_t(image.width);
        height = uint32_t(image.height);
        pixels.resize(size_t(width) * height * 4);
        std::memcpy(pixels.data(), image.data, pixels.size());
    }
    UnloadImage(image);
    return ok;
}
