#include <jni.h>
#include <android/bitmap.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>
#include "tiffio.h"
#include "EncodingInterruption.h"

namespace {
using File = std::unique_ptr<TIFF, decltype(&TIFFClose)>;

File openFile(JNIEnv *env, jstring path, const char *mode) {
    const char *name = env->GetStringUTFChars(path, nullptr);
    TIFF *file = name ? TIFFOpen(name, mode) : nullptr;
    if (name) env->ReleaseStringUTFChars(path, name);
    return File(file, TIFFClose);
}

struct Pixels {
    JNIEnv *env;
    jobject bitmap;
    AndroidBitmapInfo info{};
    void *data = nullptr;

    Pixels(JNIEnv *env, jobject bitmap) : env(env), bitmap(bitmap) {
        if (AndroidBitmap_getInfo(env, bitmap, &info) == 0 &&
            info.format == ANDROID_BITMAP_FORMAT_RGBA_F16) {
            AndroidBitmap_lockPixels(env, bitmap, &data);
        }
    }

    __fp16 *row(uint32_t y) const {
        return reinterpret_cast<__fp16 *>(static_cast<uint8_t *>(data) + y * info.stride);
    }

    ~Pixels() {
        if (!data) return;
        // AndroidBitmap_unlockPixels calls JNI and cannot run with a pending exception.
        jthrowable error = env->ExceptionOccurred();
        if (error) env->ExceptionClear();
        AndroidBitmap_unlockPixels(env, bitmap);
        if (error) env->Throw(error);
    }
};

struct Region {
    uint32_t left, top, right, bottom;
};

struct Page {
    uint32_t width, height, blockWidth, blockHeight;
    uint16_t samples, photo, format, planar, orientation = ORIENTATION_TOPLEFT;
    uint16_t alpha = EXTRASAMPLE_UNSPECIFIED;
    bool tiled;

    bool read(TIFF *in, jint index) {
        uint16_t bits;
        if (!in || index < 0 || index > UINT16_MAX ||
            (index && !TIFFSetDirectory(in, index)) ||
            !TIFFGetField(in, TIFFTAG_BITSPERSAMPLE, &bits) || bits != 16 ||
            !TIFFGetField(in, TIFFTAG_IMAGEWIDTH, &width) ||
            !TIFFGetField(in, TIFFTAG_IMAGELENGTH, &height) ||
            !width || !height || width > INT32_MAX || height > INT32_MAX ||
            !TIFFGetField(in, TIFFTAG_PHOTOMETRIC, &photo) ||
            !TIFFGetFieldDefaulted(in, TIFFTAG_SAMPLESPERPIXEL, &samples) ||
            !TIFFGetFieldDefaulted(in, TIFFTAG_PLANARCONFIG, &planar) ||
            !TIFFGetFieldDefaulted(in, TIFFTAG_SAMPLEFORMAT, &format)) return false;

        if (format != SAMPLEFORMAT_UINT && format != SAMPLEFORMAT_IEEEFP) return false;
        if (planar != PLANARCONFIG_CONTIG && planar != PLANARCONFIG_SEPARATE) return false;
        if (photo != PHOTOMETRIC_RGB && photo != PHOTOMETRIC_MINISBLACK &&
            photo != PHOTOMETRIC_MINISWHITE) return false;
        int colors = photo == PHOTOMETRIC_RGB ? 3 : 1;
        if (samples != colors && samples != colors + 1) return false;
        uint16_t count, *extras;
        if (samples > colors && TIFFGetField(in, TIFFTAG_EXTRASAMPLES, &count, &extras) && count)
            alpha = extras[0];
        TIFFGetField(in, TIFFTAG_ORIENTATION, &orientation);
        tiled = TIFFIsTiled(in);
        if (tiled) {
            if (!TIFFGetField(in, TIFFTAG_TILEWIDTH, &blockWidth) ||
                !TIFFGetField(in, TIFFTAG_TILELENGTH, &blockHeight)) return false;
        } else {
            blockWidth = width;
            if (!TIFFGetFieldDefaulted(in, TIFFTAG_ROWSPERSTRIP, &blockHeight)) return false;
            blockHeight = std::min(blockHeight, height);
        }
        return blockWidth && blockHeight && blockWidth <= INT32_MAX && blockHeight <= INT32_MAX;
    }

    template<typename Process>
    bool blocks(JNIEnv *env, TIFF *in, int64_t limit, const Region &area, Process process) const {
        EncodingInterruption interrupt(env);
        int planes = planar == PLANARCONFIG_SEPARATE ? samples : 1;
        uint64_t planeSize = uint64_t(blockWidth) * blockHeight * (samples / planes);
        if (limit <= 0 || planeSize > uint64_t(limit) / (2 * planes) ||
            planeSize > INT32_MAX / 2) return false;
        std::unique_ptr<uint16_t[]> data(new(std::nothrow) uint16_t[planeSize * planes]);
        if (!data) return false;
        for (uint32_t y = area.top / blockHeight * blockHeight; y < area.bottom; y += blockHeight) {
            int rows = tiled ? blockHeight : std::min(blockHeight, height - y);
            int bytes = rows * blockWidth * (samples / planes) * 2;
            for (uint32_t x = area.left / blockWidth * blockWidth; x < area.right; x += blockWidth) {
                if (interrupt.throwIfRequested()) return false;
                for (int plane = 0; plane < planes; ++plane) {
                    auto *dst = data.get() + plane * planeSize;
                    int size = tiled
                        ? TIFFReadEncodedTile(in, TIFFComputeTile(in, x, y, 0, plane), dst, bytes)
                        : TIFFReadEncodedStrip(in, TIFFComputeStrip(in, y, plane), dst, bytes);
                    if (size != bytes) return false;
                }
                if (!process(x, y, data.get(), planes, planeSize, bytes)) return false;
            }
        }
        return true;
    }
};

bool configure(TIFF *out, uint32_t width, uint32_t height, uint16_t photo,
               uint16_t samples, uint16_t format, uint16_t planar, uint16_t orientation,
               uint16_t alpha, int compression) {
    if (!out || !TIFFSetField(out, TIFFTAG_IMAGEWIDTH, width) ||
        !TIFFSetField(out, TIFFTAG_IMAGELENGTH, height) ||
        !TIFFSetField(out, TIFFTAG_BITSPERSAMPLE, 16) ||
        !TIFFSetField(out, TIFFTAG_SAMPLEFORMAT, format) ||
        !TIFFSetField(out, TIFFTAG_SAMPLESPERPIXEL, samples) ||
        !TIFFSetField(out, TIFFTAG_PHOTOMETRIC, photo) ||
        !TIFFSetField(out, TIFFTAG_PLANARCONFIG, planar) ||
        !TIFFSetField(out, TIFFTAG_ORIENTATION, orientation) ||
        !TIFFSetField(out, TIFFTAG_COMPRESSION, compression)) return false;
    return (samples != 2 && samples != 4) || TIFFSetField(out, TIFFTAG_EXTRASAMPLES, 1, &alpha);
}

bool decode(JNIEnv *env, jstring path, jint index, jobject bitmap, uint32_t sample,
            bool rotate, jlong limit, const Region *region) {
    File in = openFile(env, path, "r");
    Page page;
    if (!page.read(in.get(), index)) return false;
    const Region area = region ? *region : Region{0, 0, page.width, page.height};
    if (area.left >= area.right || area.top >= area.bottom ||
        area.right > page.width || area.bottom > page.height) return false;
    Pixels pixels(env, bitmap);
    int orientation = rotate ? page.orientation : ORIENTATION_TOPLEFT;
    uint32_t w = (area.right - area.left - 1) / sample + 1;
    uint32_t h = (area.bottom - area.top - 1) / sample + 1;
    bool transpose = orientation >= 5 && orientation <= 8;
    if (!pixels.data || pixels.info.width != (transpose ? h : w) ||
        pixels.info.height != (transpose ? w : h)) return false;
    const int64_t outputBytes = int64_t(pixels.info.stride) * pixels.info.height;
    if (limit <= outputBytes) return false;
    const int64_t available = limit - outputBytes;
    const bool scanlines = !page.tiled && page.blockHeight == page.height;
    auto writeBlock = [&](uint32_t x, uint32_t y, uint16_t *data, int planes, size_t planeSize, int) {
        const uint32_t bottom = std::min(area.bottom, y + (scanlines ? 1 : page.blockHeight));
        const uint32_t right = std::min(area.right, x + page.blockWidth);
        const uint32_t firstY = y <= area.top ? 0 : (y - area.top - 1) / sample + 1;
        const uint32_t firstX = x <= area.left ? 0 : (x - area.left - 1) / sample + 1;
        for (uint32_t row = firstY; area.top + row * sample < bottom; ++row) {
            for (uint32_t col = firstX; area.left + col * sample < right; ++col) {
                size_t pixel = (area.top + row * sample - y) * page.blockWidth +
                               (area.left + col * sample - x);
                auto channel = [&](int c) {
                    size_t offset = planes == 1 ? pixel * page.samples + c : pixel + planeSize * c;
                    if (page.format == SAMPLEFORMAT_UINT) return data[offset] / 65535.f;
                    __fp16 value;
                    memcpy(&value, data + offset, 2);
                    return float(value);
                };
                uint32_t u = col, v = row;
                if (orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8) u = w - 1 - u;
                if (orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7) v = h - 1 - v;
                auto *result = transpose ? pixels.row(u) + v * 4 : pixels.row(v) + u * 4;
                float a = page.alpha == EXTRASAMPLE_UNSPECIFIED ? 1.f : channel(page.samples - 1);
                for (int c = 0; c < 3; ++c) {
                    float value = channel(page.photo == PHOTOMETRIC_RGB ? c : 0);
                    if (page.photo == PHOTOMETRIC_MINISWHITE) value = 1.f - value;
                    result[c] = page.alpha == EXTRASAMPLE_UNASSALPHA ? value * a : value;
                }
                result[3] = a;
            }
        }
        return true;
    };
    if (!scanlines) return page.blocks(env, in.get(), available, area, writeBlock);

    // A compressed single strip must be read sequentially. Separate planes
    // need independent cursors so only one row per plane stays in memory.
    const int planes = page.planar == PLANARCONFIG_SEPARATE ? page.samples : 1;
    const uint64_t planeSize = uint64_t(page.width) * (page.samples / planes);
    if (planeSize > INT32_MAX / 2 || planeSize * planes * 2 > uint64_t(available) ||
        TIFFScanlineSize(in.get()) != planeSize * 2) return false;
    std::unique_ptr<uint16_t[]> data(new(std::nothrow) uint16_t[planeSize * planes]);
    if (!data) return false;
    std::vector<File> inputs;
    inputs.push_back(std::move(in));
    for (int plane = 1; plane < planes; ++plane) {
        inputs.push_back(openFile(env, path, "r"));
        auto *file = inputs.back().get();
        if (!file || (index && !TIFFSetDirectory(file, index)) ||
            TIFFScanlineSize(file) != planeSize * 2) return false;
    }
    EncodingInterruption interrupt(env);
    for (uint32_t y = 0; y < area.bottom; ++y) {
        if (interrupt.throwIfRequested()) return false;
        for (int plane = 0; plane < planes; ++plane) {
            if (TIFFReadScanline(inputs[plane].get(), data.get() + plane * planeSize, y, plane) < 0)
                return false;
        }
        if (y >= area.top && (y - area.top) % sample == 0)
            writeBlock(0, y, data.get(), planes, planeSize, 0);
    }
    return true;
}
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_beyka_tiffbitmapfactory_Tiff16_decode(JNIEnv *env, jclass, jstring path, jint index,
        jobject bitmap, jint sample, jboolean rotate, jlong limit) {
    return sample > 0 && decode(env, path, index, bitmap, sample, rotate, limit, nullptr);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_beyka_tiffbitmapfactory_Tiff16_decodeRegion(JNIEnv *env, jclass, jstring path, jint index,
        jobject bitmap, jint sample, jint left, jint top, jint right, jint bottom, jlong limit) {
    const Region area{uint32_t(left), uint32_t(top), uint32_t(right), uint32_t(bottom)};
    return sample > 0 && decode(env, path, index, bitmap, sample, false, limit, &area);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_beyka_tiffbitmapfactory_Tiff16_save(JNIEnv *env, jclass, jstring path, jobject bitmap,
        jboolean append, jint compression) {
    Pixels pixels(env, bitmap);
    if (!pixels.data) return false;
    auto width = pixels.info.width, height = pixels.info.height;
    // Preserve extended-range HDR values that cannot be represented as normalized integers.
    EncodingInterruption interrupt(env);
    int format = SAMPLEFORMAT_UINT;
    for (uint32_t y = 0; y < height && format == SAMPLEFORMAT_UINT; ++y) {
        if (interrupt.throwIfRequested()) return false;
        auto *src = pixels.row(y);
        for (uint32_t i = 0; i < width * 4; ++i) {
            if (src[i] < 0.f || src[i] > 1.f) {
                format = SAMPLEFORMAT_IEEEFP;
                break;
            }
        }
    }
    File out = openFile(env, path, append ? "a" : "w");
    if (!configure(out.get(), width, height, PHOTOMETRIC_RGB, 4, format,
                   PLANARCONFIG_CONTIG, ORIENTATION_TOPLEFT, EXTRASAMPLE_ASSOCALPHA, compression) ||
        !TIFFSetField(out.get(), TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(out.get(), 0))) return false;
    std::unique_ptr<uint16_t[]> row(new(std::nothrow) uint16_t[width * 4]);
    if (!row) return false;
    for (uint32_t y = 0; y < height; ++y) {
        if (interrupt.throwIfRequested()) return false;
        auto *src = pixels.row(y);
        if (format == SAMPLEFORMAT_IEEEFP) {
            memcpy(row.get(), src, width * 8);
        } else {
            for (uint32_t i = 0; i < width * 4; ++i) {
                float value = src[i];
                row[i] = value > 0.f ? uint16_t(value * 65535.f + 0.5f) : 0;
            }
        }
        if (TIFFWriteScanline(out.get(), row.get(), y, 0) < 0) return false;
    }
    return TIFFWriteDirectory(out.get());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_beyka_tiffbitmapfactory_Tiff16_copyPage(JNIEnv *env, jclass, jstring source, jint index,
        jstring path, jboolean append, jint compression, jlong limit) {
    File in = openFile(env, source, "r");
    Page page;
    if (!page.read(in.get(), index)) return false;
    File out = openFile(env, path, append ? "a" : "w");
    if (!configure(out.get(), page.width, page.height, page.photo, page.samples, page.format,
                   page.planar, page.orientation, page.alpha, compression)) return false;
    if (page.tiled) {
        if (!TIFFSetField(out.get(), TIFFTAG_TILEWIDTH, page.blockWidth) ||
            !TIFFSetField(out.get(), TIFFTAG_TILELENGTH, page.blockHeight)) return false;
    } else if (!TIFFSetField(out.get(), TIFFTAG_ROWSPERSTRIP, page.blockHeight)) return false;
    bool copied = page.blocks(env, in.get(), limit, {0, 0, page.width, page.height},
        [&](uint32_t x, uint32_t y, uint16_t *data, int planes, size_t planeSize, int bytes) {
            for (int plane = 0; plane < planes; ++plane) {
                auto *src = data + planeSize * plane;
                int size = page.tiled
                    ? TIFFWriteEncodedTile(out.get(), TIFFComputeTile(out.get(), x, y, 0, plane), src, bytes)
                    : TIFFWriteEncodedStrip(out.get(), TIFFComputeStrip(out.get(), y, plane), src, bytes);
                if (size != bytes) return false;
            }
            return true;
        });
    return copied && TIFFWriteDirectory(out.get());
}