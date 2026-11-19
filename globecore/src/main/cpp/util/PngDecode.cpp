#include "util/PngDecode.h"

#include <cstring>
#include <zlib.h>

namespace globecore {

namespace {

uint32_t be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

int paeth(int a, int b, int c) {
    const int p = a + b - c;
    const int pa = p > a ? p - a : a - p;
    const int pb = p > b ? p - b : b - p;
    const int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

} // namespace

bool decodePng(const uint8_t *data, size_t len, PngImage &out) {
    out = PngImage{};
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (len < 8 || std::memcmp(data, sig, 8) != 0) return false;

    int w = 0, h = 0, depth = 0, ctype = -1, interlace = 0;
    std::vector<uint8_t> plte;   // palette RGB triples
    std::vector<uint8_t> trns;   // raw tRNS payload
    std::vector<uint8_t> idat;
    size_t pos = 8;
    while (pos + 8 <= len) {
        const uint32_t clen = be32(data + pos);
        const uint8_t *type = data + pos + 4;
        if (pos + 12 + clen > len) return false;
        const uint8_t *body = data + pos + 8;
        if (std::memcmp(type, "IHDR", 4) == 0 && clen >= 13) {
            w = (int)be32(body);
            h = (int)be32(body + 4);
            depth = body[8];
            ctype = body[9];
            interlace = body[12];
        } else if (std::memcmp(type, "PLTE", 4) == 0) {
            plte.assign(body, body + clen);
        } else if (std::memcmp(type, "tRNS", 4) == 0) {
            trns.assign(body, body + clen);
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), body, body + clen);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + clen;
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    if (depth != 8 || interlace != 0 || idat.empty()) return false;
    int ch = 0;
    switch (ctype) {
        case 0: ch = 1; break;
        case 2: ch = 3; break;
        case 3: ch = 1; break;
        case 4: ch = 2; break;
        case 6: ch = 4; break;
        default: return false;
    }
    if (ctype == 3 && plte.size() < 3) return false;

    const size_t stride = (size_t)w * ch;
    std::vector<uint8_t> raw((size_t)h * (stride + 1));
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) return false;
    zs.next_in = idat.data();
    zs.avail_in = (uInt)idat.size();
    zs.next_out = raw.data();
    zs.avail_out = (uInt)raw.size();
    const int zr = inflate(&zs, Z_FINISH);
    const size_t produced = raw.size() - zs.avail_out;
    inflateEnd(&zs);
    if ((zr != Z_STREAM_END && zr != Z_OK) || produced != raw.size()) return false;

    // Unfilter in place; prev row starts zeroed (row -1).
    std::vector<uint8_t> prev(stride, 0);
    for (int y = 0; y < h; ++y) {
        uint8_t *row = raw.data() + (size_t)y * (stride + 1) + 1;
        const uint8_t ft = raw[(size_t)y * (stride + 1)];
        for (size_t i = 0; i < stride; ++i) {
            const int a = i >= (size_t)ch ? row[i - ch] : 0;
            const int b = prev[i];
            const int c = i >= (size_t)ch ? prev[i - ch] : 0;
            int v = row[i];
            switch (ft) {
                case 0: break;
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: v += paeth(a, b, c); break;
                default: return false;
            }
            row[i] = (uint8_t)v;
        }
        std::memcpy(prev.data(), row, stride);
    }

    out.w = w;
    out.h = h;
    out.rgba.resize((size_t)w * h * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t *row = raw.data() + (size_t)y * (stride + 1) + 1;
        uint8_t *dst = out.rgba.data() + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            const uint8_t *s = row + (size_t)x * ch;
            uint8_t *d = dst + (size_t)x * 4;
            switch (ctype) {
                case 0: {
                    d[0] = d[1] = d[2] = s[0];
                    d[3] = (trns.size() >= 2 && s[0] == trns[1]) ? 0 : 255;
                    break;
                }
                case 2: {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                    d[3] = (trns.size() >= 6 && s[0] == trns[1] && s[1] == trns[3] && s[2] == trns[5]) ? 0 : 255;
                    break;
                }
                case 3: {
                    const int idx = s[0];
                    if ((size_t)idx * 3 + 2 >= plte.size()) return false;
                    d[0] = plte[idx * 3]; d[1] = plte[idx * 3 + 1]; d[2] = plte[idx * 3 + 2];
                    d[3] = (size_t)idx < trns.size() ? trns[idx] : 255;
                    break;
                }
                case 4: {
                    d[0] = d[1] = d[2] = s[0];
                    d[3] = s[1];
                    break;
                }
                case 6: {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
                    break;
                }
            }
        }
    }
    return true;
}

} // namespace globecore