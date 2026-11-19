#ifndef GLOBECORE_UTIL_PNGDECODE_H
#define GLOBECORE_UTIL_PNGDECODE_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace globecore {

struct PngImage {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> rgba; // w*h*4, row-major
};

// 8-bit non-interlaced PNG (color types 0/2/3/4/6, tRNS supported).
// Pure zlib inflate: the bundled GDAL static build has no PNG driver.
bool decodePng(const uint8_t *data, size_t len, PngImage &out);

} // namespace globecore

#endif