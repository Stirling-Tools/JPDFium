// jpdfium_render.cpp - Page rendering and page-to-image conversion.

#include <fpdf_edit.h>
#include <fpdf_formfill.h>
#include <fpdf_ppo.h>
#include <fpdf_save.h>
#include <fpdfview.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <unordered_map>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_internal.h"
#include "jpdfium_staging.h"
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include <fpdf_progressive.h>

#ifdef JPDFIUM_HAS_TURBOJPEG
#include <turbojpeg.h>
#endif

namespace {

// Integer ceiling for w_px * h_px (1 GiB at 4 bytes per pixel), so the budget
// is validated on the geometry that is actually allocated rather than on a
// double product.
constexpr int64_t kMaxRenderPixelsInt = 268435456;

struct RasterTarget {
    double w_pt = 0.0;
    double h_pt = 0.0;
    int32_t w_px = 0;
    int32_t h_px = 0;
};

// Page box in points -> validated integer pixel size, or nullopt when the page,
// the dpi or the resulting geometry is unusable.
std::optional<RasterTarget> measure_raster_target(double w_pt, double h_pt, int32_t dpi) {
    // Reject non-finite geometry explicitly: every comparison against NaN is
    // false, so a NaN page size or dpi would otherwise reach the
    // floating-point to integer conversion below, which is undefined.
    if (!std::isfinite(w_pt) || !std::isfinite(h_pt) || w_pt <= 0.0 || h_pt <= 0.0 || dpi <= 0) {
        return std::nullopt;
    }
    // Truncate (not round) so pixel sizes match PDFBox and pdf.js viewports.
    const double w_px_d = w_pt * static_cast<double>(dpi) / 72.0;
    const double h_px_d = h_pt * static_cast<double>(dpi) / 72.0;
    if (!std::isfinite(w_px_d) || !std::isfinite(h_px_d) || w_px_d <= 0.0 || h_px_d <= 0.0 ||
        w_px_d > INT32_MAX || h_px_d > INT32_MAX) {
        return std::nullopt;
    }
    // Clamp positive dimensions to at least one pixel: truncation alone would
    // reject a page that rounds to one pixel, which PDFBox and the Java bounds
    // check both accept.
    const int32_t w_px = std::max(1, static_cast<int32_t>(w_px_d));
    const int32_t h_px = std::max(1, static_cast<int32_t>(h_px_d));
    // Validate the geometry that is actually allocated: a sub-pixel side clamps
    // to one pixel and can push the real frame over the checked double product,
    // and the row stride must stay representable as the int FPDFBitmap_CreateEx
    // takes.
    const int64_t pixels = static_cast<int64_t>(w_px) * static_cast<int64_t>(h_px);
    if (pixels > kMaxRenderPixelsInt) return std::nullopt;
    if (static_cast<int64_t>(w_px) * 4 > INT32_MAX) return std::nullopt;
    return RasterTarget{w_pt, h_pt, w_px, h_px};
}

std::optional<RasterTarget> measure_raster_target(FPDF_PAGE page, int32_t dpi) {
    return measure_raster_target(FPDF_GetPageWidth(page), FPDF_GetPageHeight(page), dpi);
}

inline int renderFlagsForScreen() {
    return FPDF_ANNOT | FPDF_LCD_TEXT;
}

inline int bitmapFormatForRenderer() {
#ifdef JPDFIUM_HAS_SKIA
    if (g_jpdfiumUseSkia) return FPDFBitmap_BGRA_Premul;
#endif
    return FPDFBitmap_BGRA;
}

#ifdef JPDFIUM_HAS_SKIA
static const auto kUnpremulTable = [] {
    std::array<std::array<uint8_t, 256>, 256> table{};
    for (uint32_t a = 1; a < 256; ++a) {
        for (uint32_t v = 0; v <= a; ++v) {
            table[a][v] = static_cast<uint8_t>((v * 255 + a / 2) / a);
        }
        for (uint32_t v = a + 1; v < 256; ++v) {
            table[a][v] = 255;
        }
    }
    return table;
}();

inline void bgraToRgbaInPlace(uint8_t* __restrict buf, int w, int h, int stride) {
    if (stride == w * 4) {
        int total = w * h;
        int i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        for (; i + 16 <= total; i += 16) {
            uint8x16x4_t pixels = vld4q_u8(buf + static_cast<std::ptrdiff_t>(i) * 4);
            uint8x16_t b = pixels.val[0];
            pixels.val[0] = pixels.val[2];
            pixels.val[2] = b;
            vst4q_u8(buf + static_cast<std::ptrdiff_t>(i) * 4, pixels);
        }
#elif defined(__SSSE3__)
        const __m128i mask = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
        for (; i + 4 <= total; i += 4) {
            __m128i p = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(buf + static_cast<std::ptrdiff_t>(i) * 4));
            p = _mm_shuffle_epi8(p, mask);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(buf + static_cast<std::ptrdiff_t>(i) * 4),
                             p);
        }
#endif
        // Unaligned-safe: caller buffers only guarantee byte alignment.
        for (; i < total; ++i) {
            uint32_t px = 0;
            std::memcpy(&px, buf + static_cast<std::ptrdiff_t>(i) * 4, sizeof(px));
            uint32_t swapped =
                (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
            std::memcpy(buf + static_cast<std::ptrdiff_t>(i) * 4, &swapped, sizeof(swapped));
        }
        return;
    }

    for (int row = 0; row < h; ++row) {
        uint8_t* r = buf + static_cast<std::ptrdiff_t>(row) * stride;
        for (int col = 0; col < w; ++col) {
            uint32_t px = 0;
            std::memcpy(&px, r + static_cast<std::ptrdiff_t>(col) * 4, sizeof(px));
            uint32_t swapped =
                (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
            std::memcpy(r + static_cast<std::ptrdiff_t>(col) * 4, &swapped, sizeof(swapped));
        }
    }
}

inline void unpremulAndSwapBgraInPlace(uint8_t* __restrict buf, int w, int h, int stride,
                                       bool reverse_byte_order) {
    if (stride == w * 4) {
        int total = w * h;
        uint8_t* __restrict r = buf;
        for (int i = 0; i < total; ++i, r += 4) {
            uint8_t a = r[3];
            if (a == 255) {
                if (reverse_byte_order) {
                    uint8_t b = r[0];
                    r[0] = r[2];
                    r[2] = b;
                }
                continue;
            }
            if (a == 0) {
                r[0] = 0;
                r[1] = 0;
                r[2] = 0;
                continue;
            }
            const auto& row = kUnpremulTable[a];
            uint8_t b = row[r[0]];
            uint8_t g = row[r[1]];
            uint8_t red = row[r[2]];
            if (reverse_byte_order) {
                r[0] = red;
                r[1] = g;
                r[2] = b;
            } else {
                r[0] = b;
                r[1] = g;
                r[2] = red;
            }
        }
        return;
    }

    for (int row = 0; row < h; ++row) {
        uint8_t* __restrict r = buf + static_cast<std::ptrdiff_t>(row) * stride;
        for (int col = 0; col < w; ++col, r += 4) {
            uint8_t a = r[3];
            if (a == 255) {
                if (reverse_byte_order) {
                    uint8_t b = r[0];
                    r[0] = r[2];
                    r[2] = b;
                }
                continue;
            }
            if (a == 0) {
                r[0] = 0;
                r[1] = 0;
                r[2] = 0;
                continue;
            }
            const auto& row_tbl = kUnpremulTable[a];
            uint8_t b = row_tbl[r[0]];
            uint8_t g = row_tbl[r[1]];
            uint8_t red = row_tbl[r[2]];
            if (reverse_byte_order) {
                r[0] = red;
                r[1] = g;
                r[2] = b;
            } else {
                r[0] = b;
                r[1] = g;
                r[2] = red;
            }
        }
    }
}
#endif

struct ProgressiveState {
    FPDF_BITMAP bmp = nullptr;
    uint8_t* target = nullptr;
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride = 0;
    bool reverse_byte_order = false;
    IFSDK_PAUSE pause{};
};

// Per-continue time budget so progressive rendering yields chunks instead of
// completing in a single Start call. The deadline is armed before each
// Start/Continue; the callback pauses once the budget is exceeded. A set
// cancel flag pauses immediately so cancellation is observed promptly.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization,cert-err58-cpp)
static thread_local std::chrono::steady_clock::time_point g_pauseDeadline{};
static constexpr std::chrono::milliseconds kProgressiveSliceBudget{8};

static FPDF_BOOL NeedToPauseNowCallback(IFSDK_PAUSE* pause) {
    if (!pause || !pause->user) return 0;
    const auto* cancel = static_cast<const int32_t*>(pause->user);
    if (*cancel != 0) return 1;
    return std::chrono::steady_clock::now() >= g_pauseDeadline ? 1 : 0;
}

static bool isCancelRequested(const void* cancel_flag) {
    if (!cancel_flag) return false;
    return *static_cast<const volatile int32_t*>(cancel_flag) != 0;
}

static std::mutex g_progLock;
static std::unordered_map<void*, ProgressiveState> g_progMap;

// Render a page (plus optional form widgets) into a caller-provided buffer.
// Shared by the zero-allocation FFM render paths so the Skia premultiply/
// matrix handling lives in one place.
//
// The caller contract requires capacity for all padded rows (stride * height).
// Java validates the full contract (null, read-only, scope, budget, capacity)
// before the downcall; the checks below independently reject malformed
// dimensions with overflow-safe 64-bit math so raw bridge callers cannot
// smuggle a wrapped stride past the native write paths.
static bool renderIntoArgsValid(uint64_t target_capacity, int32_t width, int32_t height,
                                int32_t stride) {
    if (width <= 0 || height <= 0 || stride <= 0) return false;
    int64_t minStride = static_cast<int64_t>(width) * 4;
    if (minStride > INT32_MAX) return false;
    if (static_cast<int64_t>(stride) < minStride) return false;
    // Capacity must cover all padded rows, not just the last pixel: every
    // native write path (bitmap creation, background fill, conversion) walks
    // full stride * height bytes.
    uint64_t required =
        static_cast<uint64_t>(static_cast<int64_t>(stride)) * static_cast<uint64_t>(height);
    return target_capacity >= required;
}

int32_t renderIntoBuffer(FPDF_PAGE page, FPDF_FORMHANDLE form, uint8_t* target,
                         uint64_t target_capacity, int32_t width, int32_t height, int32_t stride,
                         int32_t flags) {
    if (!page || !target || !renderIntoArgsValid(target_capacity, width, height, stride))
        return JPDFIUM_ERR_INVALID;

    int pdfium_flags = flags;
#ifdef JPDFIUM_HAS_SKIA
    bool reverse_byte_order = false;
    if (g_jpdfiumUseSkia && (flags & FPDF_REVERSE_BYTE_ORDER) != 0) {
        reverse_byte_order = true;
        pdfium_flags = flags & ~FPDF_REVERSE_BYTE_ORDER;
    }
#endif

    const int fmt = bitmapFormatForRenderer();
    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(width, height, fmt, target, stride);
    if (!bmp) return JPDFIUM_ERR_NATIVE;

#ifdef JPDFIUM_HAS_SKIA
    if (g_jpdfiumUseSkia) {
        double w_pt = FPDF_GetPageWidth(page);
        double h_pt = FPDF_GetPageHeight(page);
        if (!std::isfinite(w_pt) || !std::isfinite(h_pt) || w_pt <= 0 || h_pt <= 0) {
            FPDFBitmap_Destroy(bmp);
            return JPDFIUM_ERR_INVALID;
        }
        FS_MATRIX matrix = {static_cast<float>(width) / static_cast<float>(w_pt),  0, 0,
                            static_cast<float>(height) / static_cast<float>(h_pt), 0, 0};
        FS_RECTF clip = {0, 0, static_cast<float>(width), static_cast<float>(height)};
        FPDF_RenderPageBitmapWithMatrix(bmp, page, &matrix, &clip, pdfium_flags);
    } else {
        FPDF_RenderPageBitmap(bmp, page, 0, 0, width, height, 0, pdfium_flags);
    }
#else
    FPDF_RenderPageBitmap(bmp, page, 0, 0, width, height, 0, pdfium_flags);
#endif

    if (form) {
        FPDF_FFLDraw(form, bmp, page, 0, 0, width, height, 0, pdfium_flags);
    }

#ifdef JPDFIUM_HAS_SKIA
    if (g_jpdfiumUseSkia) {
        unpremulAndSwapBgraInPlace(target, width, height, stride, reverse_byte_order);
    }
#endif

    FPDFBitmap_Destroy(bmp);
    return JPDFIUM_OK;
}

}  // namespace

int32_t jpdfium_render_page_flags(int64_t page, int32_t dpi, int32_t flags, uint8_t** rgba,
                                  int32_t* width, int32_t* height) JPDFIUM_NOEXCEPT {
    PageWrapper* pw = decodePage(page);
    if (!pw || !pw->page || !rgba || !width || !height) return JPDFIUM_ERR_INVALID;
    if (dpi == INT32_MIN || dpi == 0) return JPDFIUM_ERR_INVALID;

    bool transparent = false;
    if (dpi < 0) {
        transparent = true;
        dpi = -dpi;
    }

    const std::optional<RasterTarget> target =
        measure_raster_target(FPDF_GetPageWidth(pw->page), FPDF_GetPageHeight(pw->page), dpi);
    if (!target) return JPDFIUM_ERR_INVALID;
    const int w_px = target->w_px;
    const int h_px = target->h_px;

    const int fmt = bitmapFormatForRenderer();
    uint8_t* out = allocRgbaChecked(w_px, h_px);
    if (!out) return JPDFIUM_ERR_NATIVE;

    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(w_px, h_px, fmt, out, w_px * 4);
    if (!bmp) {
        free(out);
        return JPDFIUM_ERR_NATIVE;
    }

    FPDFBitmap_FillRect(bmp, 0, 0, w_px, h_px, transparent ? 0x00000000 : 0xFFFFFFFF);
    int render_flags = flags != 0 ? flags : (transparent ? FPDF_ANNOT : renderFlagsForScreen());
#ifdef JPDFIUM_HAS_SKIA
    if (g_jpdfiumUseSkia) {
        // Skia renders premultiplied and the channel swap happens in software
        // below, so FPDF_REVERSE_BYTE_ORDER must not reach PDFium: honouring it
        // there swaps the premultiplied bytes and the software pass swaps them
        // again, swapping the channels twice. Strip it exactly as
        // renderIntoBuffer does, so callers that pass the bit get the same
        // straight RGBA output on both renderers.
        render_flags &= ~FPDF_REVERSE_BYTE_ORDER;
        FS_MATRIX matrix = {static_cast<float>(w_px) / static_cast<float>(target->w_pt), 0, 0,
                            static_cast<float>(h_px) / static_cast<float>(target->h_pt), 0, 0};
        FS_RECTF clip = {0, 0, static_cast<float>(w_px), static_cast<float>(h_px)};
        FPDF_RenderPageBitmapWithMatrix(bmp, pw->page, &matrix, &clip, render_flags);
        if (transparent) {
            unpremulAndSwapBgraInPlace(out, w_px, h_px, w_px * 4, true);
        } else {
            bgraToRgbaInPlace(out, w_px, h_px, w_px * 4);
        }
    } else {
        render_flags |= FPDF_REVERSE_BYTE_ORDER;
        FPDF_RenderPageBitmap(bmp, pw->page, 0, 0, w_px, h_px, 0, render_flags);
    }
#else
    render_flags |= FPDF_REVERSE_BYTE_ORDER;
    FPDF_RenderPageBitmap(bmp, pw->page, 0, 0, w_px, h_px, 0, render_flags);
#endif

    FPDFBitmap_Destroy(bmp);
    *rgba = out;
    *width = w_px;
    *height = h_px;
    return JPDFIUM_OK;
}

int32_t jpdfium_render_page(int64_t page, int32_t dpi, uint8_t** rgba, int32_t* width,
                            int32_t* height) {
    try {
        return jpdfium_render_page_flags(page, dpi, 0, rgba, width, height);

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_render_page_into(void* fpdf_page, uint8_t* target, uint64_t target_capacity,
                                 int32_t width, int32_t height, int32_t stride, int32_t flags) {
    try {
        return renderIntoBuffer(static_cast<FPDF_PAGE>(fpdf_page), nullptr, target, target_capacity,
                                width, height, stride, flags);

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_render_page_form_into(void* fpdf_page, void* form, uint8_t* target,
                                      uint64_t target_capacity, int32_t width, int32_t height,
                                      int32_t stride, int32_t flags) {
    try {
        return renderIntoBuffer(static_cast<FPDF_PAGE>(fpdf_page),
                                static_cast<FPDF_FORMHANDLE>(form), target, target_capacity, width,
                                height, stride, flags);

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_render_page_progressive_start(void* fpdf_page, uint8_t* target,
                                              uint64_t target_capacity, int32_t width,
                                              int32_t height, int32_t stride, int32_t flags,
                                              void* cancel_flag) JPDFIUM_NOEXCEPT {
    if (!fpdf_page || !target || !renderIntoArgsValid(target_capacity, width, height, stride))
        return JPDFIUM_ERR_INVALID;

    FPDF_PAGE page = static_cast<FPDF_PAGE>(fpdf_page);
    int pdfium_flags = flags;
    bool reverse_byte_order = false;
#ifdef JPDFIUM_HAS_SKIA
    if (g_jpdfiumUseSkia && (flags & FPDF_REVERSE_BYTE_ORDER) != 0) {
        reverse_byte_order = true;
        pdfium_flags = flags & ~FPDF_REVERSE_BYTE_ORDER;
    }
#endif

    const int fmt = bitmapFormatForRenderer();
    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(width, height, fmt, target, stride);
    if (!bmp) return JPDFIUM_ERR_NATIVE;

    // PDFium keeps a single progressive context per FPDF_PAGE. Tear down any
    // stale entry BEFORE installing the new context: closing after Start
    // would destroy the render that was just begun. This runs ahead of the
    // pre-cancelled path too, so a cancelled restart cannot leave the old
    // entry behind to resume into a freed caller buffer later.
    //
    // Map operations can throw (allocation failure); this function is noexcept,
    // so translate any C++ exception to an error instead of terminating.
    try {
        {
            std::lock_guard<std::mutex> lock(g_progLock);
            auto existing = g_progMap.find(fpdf_page);
            if (existing != g_progMap.end()) {
                FPDF_RenderPage_Close(page);
                if (existing->second.bmp) FPDFBitmap_Destroy(existing->second.bmp);
                g_progMap.erase(existing);
            }
        }
    } catch (...) {
        FPDFBitmap_Destroy(bmp);
        return JPDFIUM_ERR_NATIVE;
    }

    if (isCancelRequested(cancel_flag)) {
        FPDFBitmap_Destroy(bmp);
        return JPDFIUM_RENDER_FAILED;
    }

    ProgressiveState state;
    state.bmp = bmp;
    state.target = target;
    state.width = width;
    state.height = height;
    state.stride = stride;
    state.reverse_byte_order = reverse_byte_order;
    state.pause.version = 1;
    state.pause.NeedToPauseNow = NeedToPauseNowCallback;
    state.pause.user = cancel_flag;

    g_pauseDeadline = std::chrono::steady_clock::now() + kProgressiveSliceBudget;
    int status =
        FPDF_RenderPageBitmap_Start(bmp, page, 0, 0, width, height, 0, pdfium_flags, &state.pause);
    if (status == FPDF_RENDER_TOBECONTINUED || status == FPDF_RENDER_READY) {
        try {
            std::lock_guard<std::mutex> lock(g_progLock);
            g_progMap[fpdf_page] = state;
        } catch (...) {
            FPDF_RenderPage_Close(page);
            FPDFBitmap_Destroy(bmp);
            return JPDFIUM_ERR_NATIVE;
        }
        return JPDFIUM_RENDER_TOBECONTINUED;
    }

    FPDF_RenderPage_Close(page);
    FPDFBitmap_Destroy(bmp);
    if (status == FPDF_RENDER_DONE) {
#ifdef JPDFIUM_HAS_SKIA
        if (g_jpdfiumUseSkia) {
            unpremulAndSwapBgraInPlace(target, width, height, stride, reverse_byte_order);
        }
#endif
        return JPDFIUM_RENDER_DONE;
    }
    return JPDFIUM_RENDER_FAILED;
}

int32_t jpdfium_render_page_progressive_continue(void* fpdf_page,
                                                 void* cancel_flag) JPDFIUM_NOEXCEPT {
    if (!fpdf_page) return JPDFIUM_ERR_INVALID;

    // noexcept boundary: map operations may throw on allocation failure.
    ProgressiveState state;
    try {
        std::lock_guard<std::mutex> lock(g_progLock);
        auto it = g_progMap.find(fpdf_page);
        if (it == g_progMap.end()) return JPDFIUM_ERR_NOT_FOUND;
        state = it->second;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
    // Cancellation is terminal: tear down the render so callers looping on
    // TO_BE_CONTINUED always terminate instead of spinning forever.
    if (isCancelRequested(cancel_flag)) {
        try {
            std::lock_guard<std::mutex> lock(g_progLock);
            g_progMap.erase(fpdf_page);
            // NOLINTNEXTLINE(bugprone-empty-catch)
        } catch (...) {
            // Map erase cannot usefully fail here; teardown continues below.
        }
        FPDF_PAGE page = static_cast<FPDF_PAGE>(fpdf_page);
        FPDF_RenderPage_Close(page);
        if (state.bmp) FPDFBitmap_Destroy(state.bmp);
        return JPDFIUM_RENDER_FAILED;
    }
    state.pause.user = cancel_flag;
    FPDF_PAGE page = static_cast<FPDF_PAGE>(fpdf_page);
    g_pauseDeadline = std::chrono::steady_clock::now() + kProgressiveSliceBudget;
    int status = FPDF_RenderPage_Continue(page, &state.pause);
    if (status == FPDF_RENDER_TOBECONTINUED || status == FPDF_RENDER_READY) {
        return JPDFIUM_RENDER_TOBECONTINUED;
    }

    try {
        std::lock_guard<std::mutex> lock(g_progLock);
        g_progMap.erase(fpdf_page);
        // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (...) {
        // Best-effort erase on the terminal path; Close/Destroy still run.
    }
    FPDF_RenderPage_Close(page);
    FPDFBitmap_Destroy(state.bmp);
    if (status == FPDF_RENDER_DONE) {
#ifdef JPDFIUM_HAS_SKIA
        if (g_jpdfiumUseSkia) {
            unpremulAndSwapBgraInPlace(state.target, state.width, state.height, state.stride,
                                       state.reverse_byte_order);
        }
#endif
        return JPDFIUM_RENDER_DONE;
    }
    return JPDFIUM_RENDER_FAILED;
}

void jpdfium_render_page_progressive_close(void* fpdf_page) JPDFIUM_NOEXCEPT {
    if (!fpdf_page) return;

    ProgressiveState state;
    bool found = false;
    try {
        std::lock_guard<std::mutex> lock(g_progLock);
        auto it = g_progMap.find(fpdf_page);
        if (it != g_progMap.end()) {
            state = it->second;
            g_progMap.erase(it);
            found = true;
        }
    } catch (...) {
        // Lookup-only failure in a void closer; nothing to report or clean.
        return;
    }
    if (found) {
        FPDF_PAGE page = static_cast<FPDF_PAGE>(fpdf_page);
        FPDF_RenderPage_Close(page);
        if (state.bmp) FPDFBitmap_Destroy(state.bmp);
    }
}

void jpdfium_render_abandon_progressive(void* fpdf_page) noexcept {
    jpdfium_render_page_progressive_close(fpdf_page);
}

void jpdfium_render_forget_progressive(void* fpdf_page) noexcept {
    // Stale-page path: the owning document was already freed and replaced, so
    // calling FPDF_RenderPage_Close on the dangling page would be a
    // use-after-free. Drop the map entry and destroy only the caller-owned
    // bitmap wrapper; the PDFium progressive context dies with its document.
    if (!fpdf_page) return;
    try {
        std::lock_guard<std::mutex> lock(g_progLock);
        auto it = g_progMap.find(fpdf_page);
        if (it != g_progMap.end()) {
            if (it->second.bmp) FPDFBitmap_Destroy(it->second.bmp);
            g_progMap.erase(it);
        }
        // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (...) {
        // Best-effort cleanup in a noexcept closer.
    }
}

void jpdfium_free_buffer(uint8_t* buffer) noexcept {
    free(buffer);
}

namespace {

// A raster frame kept for reuse between renders must not stay mapped for the
// lifetime of a long-lived document. Ordinary page geometry is worth keeping
// (A4 at 150 dpi is ~8.7 MiB); past this budget the frame is released as soon as
// the pass ends, so per-document retention stays bounded instead of approaching
// the kMaxRenderPixelsInt ceiling (1 GiB at 4 bytes per pixel). This bounds one
// document, not the process: a trim or process-level budget would be the lever
// for many open documents.
constexpr size_t kRetainRasterFrameBytes = 32ull * 1024 * 1024;

#ifdef JPDFIUM_HAS_TURBOJPEG
// Configured JPEG quality: 1-100 picks quality, 0 (or invalid) lossless, -1 unset.
int flattenJpegQualityEnv() {
    static const int quality = []() {
        const char* value = getenv("JPDFIUM_FLATTEN_JPEG_QUALITY");
        if (!value) return -1;
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (end == value || *end != '\0' || parsed < 0 || parsed > 100) return 0;
        return static_cast<int>(parsed);
    }();
    return quality;
}

int resolveFlattenJpegQuality(int defaultQuality) {
    const int configured = flattenJpegQualityEnv();
    return configured < 0 ? defaultQuality : configured;
}
#else
int resolveFlattenJpegQuality(int) {
    return 0;
}
#endif

#ifdef JPDFIUM_HAS_TURBOJPEG

// FPDF_FILEACCESS reader over an in-memory JPEG buffer.
int jpegGetBlock(void* param, unsigned long position, unsigned char* buffer, unsigned long size) {
    const auto* jpeg = static_cast<const std::vector<unsigned char>*>(param);
    if (position + size > jpeg->size()) {
        return 0;
    }
    memcpy(buffer, jpeg->data() + position, size);
    return 1;
}

// Owns one TurboJPEG compressor so a throwing buffer allocation between init
// and compression cannot leak the handle.
struct TjCompressor {
    tjhandle handle = tjInitCompress();

    TjCompressor() = default;
    ~TjCompressor() {
        if (handle) tjDestroy(handle);
    }

    TjCompressor(const TjCompressor&) = delete;
    TjCompressor& operator=(const TjCompressor&) = delete;

    explicit operator bool() const {
        return handle != nullptr;
    }
};

// Encodes the rendered BGRx frame as a baseline JPEG and embeds it as a
// DCTDecode stream instead of 6 MiB of raw pixels.
bool embedJpeg(FPDF_PAGEOBJECT imageObject, FPDF_BITMAP bmp, int quality) {
    const int width = FPDFBitmap_GetWidth(bmp);
    const int height = FPDFBitmap_GetHeight(bmp);
    const int stride = FPDFBitmap_GetStride(bmp);
    const auto* pixels = static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(bmp));
    if (width <= 0 || height <= 0 || !pixels) {
        return false;
    }

    TjCompressor tj;
    if (!tj) {
        return false;
    }
    const unsigned long needed = tjBufSize(width, height, TJSAMP_420);
    if (needed == 0 || needed == static_cast<unsigned long>(-1)) {
        return false;
    }
    std::vector<unsigned char> jpeg(static_cast<size_t>(needed));
    unsigned char* out = jpeg.data();
    unsigned long outSize = static_cast<unsigned long>(jpeg.size());
    const int rc = tjCompress2(tj.handle, pixels, width, stride, height, TJPF_BGRX, &out, &outSize,
                               TJSAMP_420, quality, TJFLAG_FASTDCT | TJFLAG_NOREALLOC);
    if (rc != 0 || outSize == 0) {
        return false;
    }
    jpeg.resize(outSize);

    FPDF_FILEACCESS access = {};
    access.m_FileLen = static_cast<unsigned long>(jpeg.size());
    access.m_GetBlock = jpegGetBlock;
    access.m_Param = &jpeg;
    return FPDFImageObj_LoadJpegFileInline(nullptr, 0, imageObject, &access) != 0;
}
#endif  // JPDFIUM_HAS_TURBOJPEG

// Renders `page` (geometry in `target`) into the caller-owned `bmp` and imports a finished image
// page of that bitmap at `insertAt`, leaving the original page in place. `bmp` is filled white
// first: a page does not paint its own background, and a reused bitmap may still hold the previous
// page's pixels. `page` is closed before the page tree is restructured.
// `renderFlags` are the PDFium render flags (FPDF_ANNOT, FPDF_PRINTING, ...) for the raster.
int32_t prepare_replacement_page(DocWrapper* dw, int32_t insertAt, UniquePage& page,
                                 FPDF_BITMAP bmp, const RasterTarget& target, int renderFlags,
                                 int jpegQuality) {
    try {
        const double w_pt = target.w_pt;
        const double h_pt = target.h_pt;
        const int w_px = target.w_px;
        const int h_px = target.h_px;
        FPDFBitmap_FillRect(bmp, 0, 0, w_px, h_px, 0xFFFFFFFF);
#ifdef JPDFIUM_HAS_SKIA
        if (g_jpdfiumUseSkia) {
            FS_MATRIX matrix = {static_cast<float>(w_px) / static_cast<float>(w_pt), 0, 0,
                                static_cast<float>(h_px) / static_cast<float>(h_pt), 0, 0};
            FS_RECTF clip = {0, 0, static_cast<float>(w_px), static_cast<float>(h_px)};
            FPDF_RenderPageBitmapWithMatrix(bmp, page.get(), &matrix, &clip, renderFlags);
        } else {
            FPDF_RenderPageBitmap(bmp, page.get(), 0, 0, w_px, h_px, 0, renderFlags);
        }
#else
        FPDF_RenderPageBitmap(bmp, page.get(), 0, 0, w_px, h_px, 0, renderFlags);
#endif

        page.reset();  // done with the source page before restructuring the document

        // Generate the replacement page in a scratch document, then import it.
        // FPDFPage_GenerateContent walks the WHOLE destination page tree
        // (CPDF_PageContentGenerator::UpdateResourcesDict -> IsPageResourceShared)
        // and the pinned prebuilt's CPDF_Page constructor CHECKs that every
        // enumerated page dict is a page-tree leaf. A malformed document whose
        // flat page map exposes a branch dict therefore traps inside the
        // destination. The scratch document has a well-formed page tree, and
        // FPDF_ImportPages copies the finished page (generated content stream
        // and image resource) into the destination at insertAt. The original
        // pages stay in place until the import succeeds, so any failure here
        // leaves the document exactly as it was.
        struct DocumentCloser {
            void operator()(FPDF_DOCUMENT document) const noexcept {
                if (document) FPDF_CloseDocument(document);
            }
        };
        std::unique_ptr<std::remove_pointer_t<FPDF_DOCUMENT>, DocumentCloser> scratch(
            FPDF_CreateNewDocument());
        if (!scratch) return JPDFIUM_ERR_NATIVE;

        // The replacement page and its document-bound image object live in the
        // scratch document until the import moves them across.
        UniquePage newPage(FPDFPage_New(scratch.get(), 0, w_pt, h_pt));
        if (!newPage) return JPDFIUM_ERR_NATIVE;

        // Own the image object until it is inserted; the page takes ownership at
        // FPDFPage_InsertObject.
        UniquePageObject imgObj(FPDFPageObj_NewImageObj(scratch.get()));
        if (!imgObj) return JPDFIUM_ERR_NATIVE;

        // SetBitmap copies the pixels into the object, so the bitmap is no longer
        // needed afterwards and is released with bmp.
        // The DCT path stores one compressed image instead of the raw 6 MiB.
        bool embedded = false;
        (void)jpegQuality;
#ifdef JPDFIUM_HAS_TURBOJPEG
        embedded = jpegQuality > 0 && embedJpeg(imgObj.get(), bmp, jpegQuality);
#endif
        if (!embedded && !FPDFImageObj_SetBitmap(nullptr, 0, imgObj.get(), bmp)) {
            return JPDFIUM_ERR_NATIVE;
        }

        // A bitmap without pixels yields an image object the content generator
        // silently skips, so refuse the page rather than commit it blank.
        unsigned int img_w = 0;
        unsigned int img_h = 0;
        if (!FPDFImageObj_GetImagePixelSize(imgObj.get(), &img_w, &img_h) || img_w == 0 ||
            img_h == 0) {
            return JPDFIUM_ERR_NATIVE;
        }

        FS_MATRIX matrix = {static_cast<float>(w_pt), 0, 0, static_cast<float>(h_pt), 0, 0};
        FPDFPageObj_SetMatrix(imgObj.get(), &matrix);

        if (!FPDFPage_InsertObject(newPage.get(), imgObj.get())) return JPDFIUM_ERR_NATIVE;
        // NOLINTNEXTLINE(bugprone-unused-return-value)
        (void)imgObj.release();  // the page owns it now
        if (!FPDFPage_GenerateContent(newPage.get())) return JPDFIUM_ERR_NATIVE;
        // A generated replacement page must carry the image object; PDFium drops
        // an image it cannot stream, so never import a content-less page.
        if (FPDFPage_CountObjects(newPage.get()) < 1) return JPDFIUM_ERR_NATIVE;
        newPage.reset();

        // Import the finished page at insertAt. On failure the destination is
        // untouched and the scratch document is closed.
        const int pagesBeforeImport = FPDF_GetPageCount(dw->core->doc);
        if (!FPDF_ImportPages(dw->core->doc, scratch.get(), "1", insertAt)) {
            return JPDFIUM_ERR_NATIVE;
        }
        scratch.reset();
        // A malformed tree (e.g. the page object doubling as the /Pages
        // root) can make the import restructure the document instead of
        // appending one page. Refuse to commit on top of that: callers
        // delete the original page next, which would destroy the catalog.
        // The import already changed the document, so this is a committed
        // mutation that callers must invalidate page state for.
        if (FPDF_GetPageCount(dw->core->doc) != pagesBeforeImport + 1) {
            return JPDFIUM_ERR_CONTENT_MUTATED;
        }
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

// Serialize + reopen round-trip through a temp file. In-memory page
// loading cannot see commit damage where the deleted original page object
// doubled as a structural object (catalog or /Pages root): the cached
// page map still loads pages, but the saved trailer points at the deleted
// object. The verification copy is streamed to disk (no in-memory size
// cap, so large file-backed documents verify too) and saved with security
// removed, so reopening it needs no password; the live document's
// encryption is untouched. When maySkip is set, returns true when
// verification is unavailable (temp file cannot be created) rather than
// failing a valid operation; explicit verifiers pass false so success
// always means the verification actually ran.
bool documentRoundTrips(FPDF_DOCUMENT doc, bool maySkip) {
    struct FileWriter : FPDF_FILEWRITE {
        FILE* file = nullptr;
        static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
            auto* writer = static_cast<FileWriter*>(self);
            return std::fwrite(data, 1, size, writer->file) == size ? 1 : 0;
        }
    };
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) dir = ".";
    // Exclusive, owner-only create (the copy carries security removed):
    // a predictable name in a shared temp dir would let another local user
    // pre-plant a symlink or read the plaintext during verification.
    jpdfium_staging::StagedFile staged;
    try {
        jpdfium_staging::OpenUniqueSibling((dir / "jpdfium-verify.pdf").string(), &staged);
    } catch (...) {
        return maySkip;  // verification unavailable
    }
    // Scoped cleanup so a throw below (e.g. NativePath allocation) cannot
    // leak the open descriptor or strand the temp file. The cleanup uses
    // only C stdio so it cannot throw. Explicit paths below release the
    // guard after their checked fclose/remove.
    struct StagedGuard {
        FILE* file = nullptr;
        std::string path;
        StagedGuard(FILE* f, std::string p) : file(f), path(std::move(p)) {}
        StagedGuard(const StagedGuard&) = delete;
        StagedGuard& operator=(const StagedGuard&) = delete;
        ~StagedGuard() {
            if (file) std::fclose(file);
            if (!path.empty()) std::remove(path.c_str());
        }
    };
    StagedGuard guard{staged.file, staged.path};
    staged.file = nullptr;
    const std::filesystem::path path = jpdfium_staging::NativePath(staged.path);
    FILE* file = guard.file;
    FileWriter writer;
    writer.version = 1;
    writer.WriteBlock = FileWriter::Write;
    writer.file = file;
    const bool saved =
        FPDF_SaveAsCopy(doc, &writer, FPDF_NO_INCREMENTAL | FPDF_REMOVE_SECURITY) != 0;
    const bool closed = std::fclose(file) == 0;
    guard.file = nullptr;  // fclose already attempted; guard must not retry
    if (!saved || !closed) {
        std::filesystem::remove(path, ec);
        guard.path.clear();
        return false;
    }
    FPDF_DOCUMENT reopened = FPDF_LoadDocument(staged.path.c_str(), nullptr);
    bool ok = false;
    if (reopened) {
        ok = FPDF_GetPageCount(reopened) == FPDF_GetPageCount(doc);
        // Close before removing: on Windows the open handle would block
        // deletion and strand a complete security-removed copy.
        FPDF_CloseDocument(reopened);
    }
    std::filesystem::remove(path, ec);
    guard.path.clear();
    return ok;
}

// Replaces the page at `pageIndex` in place, importing the finished replacement before the
// original is dropped so a failure here leaves the document exactly as it was.
int32_t rasterize_page_into(DocWrapper* dw, int32_t pageIndex, UniquePage& page, FPDF_BITMAP bmp,
                            const RasterTarget& target, bool verify) {
    try {
        const int32_t rc =
            prepare_replacement_page(dw, pageIndex + 1, page, bmp, target,
                                     FPDF_ANNOT | FPDF_PRINTING, resolveFlattenJpegQuality(0));
        if (rc == JPDFIUM_ERR_CONTENT_MUTATED) {
            // The import committed a structural change before failing;
            // invalidate stale page handles before reporting it.
            ++dw->core->generation;
            return rc;
        }
        if (rc != JPDFIUM_OK) return rc;

        // Commit: the replacement now occupies the slot the original is leaving.
        FPDFPage_Delete(dw->core->doc, pageIndex);
        ++dw->core->generation;
        // The replacement must now occupy the slot. On a malformed tree
        // where the original page object doubled as a structural object
        // (catalog or /Pages root), deleting it can destroy the document
        // instead; fail loudly here rather than reporting success and
        // letting a later save emit unreadable bytes.
        if (verify && !documentRoundTrips(dw->core->doc, true)) {
            return JPDFIUM_ERR_CONTENT_MUTATED;
        }
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t pageToImageImpl(int64_t docHandle, int32_t pageIndex, int32_t dpi, bool verify) {
    try {
        DocWrapper* dw = decodeDoc(docHandle);
        if (!dw || !dw->core->doc) return JPDFIUM_ERR_INVALID;

        UniquePage page(FPDF_LoadPage(dw->core->doc, pageIndex));
        if (!page) return JPDFIUM_ERR_NOT_FOUND;

        const std::optional<RasterTarget> target = measure_raster_target(page.get(), dpi);
        if (!target) return JPDFIUM_ERR_INVALID;

        // One scratch frame per open document: a fresh page-size bitmap per call
        // costs a new mapping and its first-touch faults on every page.
        DocCore& core = *dw->core;
        FPDF_BITMAP frame = core.rasterFrame.acquire(target->w_px, target->h_px);
        if (!frame) return JPDFIUM_ERR_NATIVE;
        const int32_t rc = rasterize_page_into(dw, pageIndex, page, frame, *target, verify);
        // Reuse only pays off for ordinary page sizes, so an oversized frame is
        // released as soon as the page has been rendered.
        core.rasterFrame.trimTo(kRetainRasterFrameBytes);
        return rc;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t flattenToImagesImpl(int64_t docHandle, int32_t dpi, int renderFlags,
                            int64_t maxPixels) noexcept {
    // Until the originals are dropped the pass can still be undone, so a failure
    // before that point returns the plain error instead of CONTENT_MUTATED.
    bool committed = false;
    try {
        DocWrapper* dw = decodeDoc(docHandle);
        if (!dw || !dw->core->doc) return JPDFIUM_ERR_INVALID;
        if (dpi <= 0 || maxPixels < 0) return JPDFIUM_ERR_INVALID;
        // The scratch frame and embedJpeg are BGRx; honoring the caller's
        // byte-order flag would swap red and blue in the embedded page.
        renderFlags &= ~FPDF_REVERSE_BYTE_ORDER;

        DocCore& core = *dw->core;
        // Release an oversized scratch frame however this pass exits, so a failed
        // pass cannot leave a large frame mapped until the document closes.
        struct TrimOnExit {
            RasterFrame* frame;
            ~TrimOnExit() {
                frame->trimTo(kRetainRasterFrameBytes);
            }
        } trim_on_exit{&core.rasterFrame};

        const int count = FPDF_GetPageCount(core.doc);
        const int jpegQuality = resolveFlattenJpegQuality(85);
        // Validate the configured pixel budget across the whole document before
        // allocating a raster frame or staging any replacement page.
        if (maxPixels > 0) {
            for (int i = 0; i < count; ++i) {
                UniquePage page(FPDF_LoadPage(core.doc, i));
                if (!page) return JPDFIUM_ERR_NOT_FOUND;
                const std::optional<RasterTarget> target = measure_raster_target(page.get(), dpi);
                if (!target) return JPDFIUM_ERR_INVALID;
                if (static_cast<int64_t>(target->w_px) * target->h_px > maxPixels) {
                    return JPDFIUM_ERR_RENDER_LIMIT;
                }
            }
        }

        // Replacements are appended, so the originals keep their indices while
        // every page is prepared and the pass can still be rolled back completely.
        struct AppendedPages {
            DocWrapper* dw;
            int base;
            int count;
            bool* committed;
            ~AppendedPages() {
                if (*committed) return;
                for (int i = count; i-- > 0;) FPDFPage_Delete(dw->core->doc, base + i);
            }
        } appended{dw, count, 0, &committed};

        for (int i = 0; i < count; ++i) {
            UniquePage page(FPDF_LoadPage(core.doc, i));
            if (!page) return JPDFIUM_ERR_NOT_FOUND;
            const std::optional<RasterTarget> target = measure_raster_target(page.get(), dpi);
            if (!target) return JPDFIUM_ERR_INVALID;
            // Borrow the document scratch frame: the per-page and batch paths
            // share one frame, so a pass never holds two page-size bitmaps.
            FPDF_BITMAP frame = core.rasterFrame.acquire(target->w_px, target->h_px);
            if (!frame) return JPDFIUM_ERR_NATIVE;
            const int32_t rc = prepare_replacement_page(dw, FPDF_GetPageCount(core.doc), page,
                                                        frame, *target, renderFlags, jpegQuality);
            if (rc == JPDFIUM_ERR_CONTENT_MUTATED) {
                // Import committed a structural change: do not roll back by
                // index on a restructured tree. Invalidate page state and
                // report the committed mutation.
                committed = true;
                ++core.generation;
                return rc;
            }
            if (rc != JPDFIUM_OK) return rc;
            ++appended.count;
        }

        // Every replacement is generated and imported, so the pass is now
        // committed. Drop the originals; the replacements shift down into their
        // slots. Past this point the document can no longer be restored.
        for (int i = count - 1; i >= 0; --i) FPDFPage_Delete(core.doc, i);
        committed = true;
        for (int i = 0; i < count; ++i) ++core.generation;
        // Same structural-object hazard as the single-page path: if an
        // original page doubled as the catalog//Pages root, deleting it
        // destroyed the document. Report the committed damage instead of
        // success. (The replacements are already in place and are not
        // rolled back past the commit point above.)
        // Explicit verification: a missing temp file must not turn the check
        // into success after the originals were dropped.
        if (count > 0 && !documentRoundTrips(core.doc, false)) {
            return JPDFIUM_ERR_CONTENT_MUTATED;
        }
        return JPDFIUM_OK;
    } catch (...) {
        return committed ? JPDFIUM_ERR_CONTENT_MUTATED : JPDFIUM_ERR_NATIVE;
    }
}

}  // namespace

int32_t jpdfium_page_to_image(int64_t docHandle, int32_t pageIndex, int32_t dpi) {
    return pageToImageImpl(docHandle, pageIndex, dpi, true);
}

// Batch variant: callers verify once via jpdfium_doc_verify_roundtrip.
int32_t jpdfium_page_to_image_nv(int64_t docHandle, int32_t pageIndex, int32_t dpi) {
    return pageToImageImpl(docHandle, pageIndex, dpi, false);
}

int32_t jpdfium_doc_flatten_to_images(int64_t docHandle, int32_t dpi) noexcept {
    return flattenToImagesImpl(docHandle, dpi, FPDF_ANNOT | FPDF_PRINTING, 0);
}

int32_t jpdfium_doc_flatten_to_images_ex(int64_t docHandle, int32_t dpi, int32_t renderFlags,
                                         int64_t maxPixels) noexcept {
    return flattenToImagesImpl(docHandle, dpi, renderFlags, maxPixels);
}

namespace {
struct JpegMemAccess {
    FPDF_FILEACCESS fa{};
    const uint8_t* data = nullptr;
    size_t size = 0;
};

int jpegMemGetBlock(void* param, unsigned long position, unsigned char* pBuf, unsigned long size) {
    auto* m = static_cast<JpegMemAccess*>(param);
    if (!m || position > m->size || size > m->size - position) return 0;
    std::memcpy(pBuf, m->data + position, size);
    return 1;
}
}  // namespace

int32_t jpdfium_doc_rebuild_clean(int64_t docHandle) JPDFIUM_NOEXCEPT {
    try {
        DocWrapper* dw = decodeDoc(docHandle);
        if (!dw || !dw->core->doc) return JPDFIUM_ERR_INVALID;

        FPDF_DOCUMENT clean = FPDF_CreateNewDocument();
        if (!clean) return JPDFIUM_ERR_NATIVE;

        int pageCount = FPDF_GetPageCount(dw->core->doc);
        if (pageCount > 0 && !FPDF_ImportPages(clean, dw->core->doc, nullptr, 0)) {
            FPDF_CloseDocument(clean);
            return JPDFIUM_ERR_NATIVE;
        }

        FPDF_CloseDocument(dw->core->doc);
        dw->core->doc = clean;
        ++dw->core->generation;
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

namespace {
int32_t pageReplaceWithJpegImpl(int64_t docHandle, int32_t pageIndex, const uint8_t* jpegData,
                                int64_t jpegLen, float wPt, float hPt, bool verify) {
    try {
        DocWrapper* dw = decodeDoc(docHandle);
        if (!dw || !dw->core->doc || !jpegData || jpegLen <= 0 || !std::isfinite(wPt) ||
            !std::isfinite(hPt) || wPt <= 0.0f || hPt <= 0.0f) {
            return JPDFIUM_ERR_INVALID;
        }
        int pageCount = FPDF_GetPageCount(dw->core->doc);
        if (pageIndex < 0 || pageIndex >= pageCount) return JPDFIUM_ERR_NOT_FOUND;

        struct DocumentCloser {
            void operator()(FPDF_DOCUMENT document) const noexcept {
                if (document) FPDF_CloseDocument(document);
            }
        };
        std::unique_ptr<std::remove_pointer_t<FPDF_DOCUMENT>, DocumentCloser> scratch(
            FPDF_CreateNewDocument());
        if (!scratch) return JPDFIUM_ERR_NATIVE;

        UniquePage newPage(FPDFPage_New(scratch.get(), 0, wPt, hPt));
        if (!newPage) return JPDFIUM_ERR_NATIVE;

        UniquePageObject imgObj(FPDFPageObj_NewImageObj(scratch.get()));
        if (!imgObj) return JPDFIUM_ERR_NATIVE;

        JpegMemAccess mem{};
        mem.data = jpegData;
        mem.size = static_cast<size_t>(jpegLen);
        mem.fa.m_FileLen = static_cast<unsigned long>(mem.size);
        mem.fa.m_GetBlock = &jpegMemGetBlock;
        mem.fa.m_Param = &mem;

        if (!FPDFImageObj_LoadJpegFileInline(nullptr, 0, imgObj.get(), &mem.fa)) {
            return JPDFIUM_ERR_NATIVE;
        }

        FS_MATRIX matrix = {wPt, 0, 0, hPt, 0, 0};
        FPDFPageObj_SetMatrix(imgObj.get(), &matrix);

        if (!FPDFPage_InsertObject(newPage.get(), imgObj.get())) return JPDFIUM_ERR_NATIVE;
        // NOLINTNEXTLINE(bugprone-unused-return-value)
        (void)imgObj.release();
        if (!FPDFPage_GenerateContent(newPage.get())) return JPDFIUM_ERR_NATIVE;
        newPage.reset();

        const int pagesBeforeImport = FPDF_GetPageCount(dw->core->doc);
        if (!FPDF_ImportPages(dw->core->doc, scratch.get(), "1", pageIndex + 1)) {
            return JPDFIUM_ERR_NATIVE;
        }
        scratch.reset();
        // See prepare_replacement_page: refuse to commit when the import
        // restructured a malformed tree instead of appending one page.
        if (FPDF_GetPageCount(dw->core->doc) != pagesBeforeImport + 1) {
            ++dw->core->generation;
            return JPDFIUM_ERR_CONTENT_MUTATED;
        }

        FPDFPage_Delete(dw->core->doc, pageIndex);
        ++dw->core->generation;
        if (verify && !documentRoundTrips(dw->core->doc, true)) return JPDFIUM_ERR_CONTENT_MUTATED;
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}
}  // namespace

int32_t jpdfium_page_replace_with_jpeg(int64_t docHandle, int32_t pageIndex,
                                       const uint8_t* jpegData, int64_t jpegLen, float wPt,
                                       float hPt) JPDFIUM_NOEXCEPT {
    return pageReplaceWithJpegImpl(docHandle, pageIndex, jpegData, jpegLen, wPt, hPt, true);
}

// No-verify variant for batch callers: verify once afterwards through
// jpdfium_doc_verify_roundtrip instead of saving the whole document per page.
int32_t jpdfium_page_replace_with_jpeg_nv(int64_t docHandle, int32_t pageIndex,
                                          const uint8_t* jpegData, int64_t jpegLen, float wPt,
                                          float hPt) JPDFIUM_NOEXCEPT {
    return pageReplaceWithJpegImpl(docHandle, pageIndex, jpegData, jpegLen, wPt, hPt, false);
}

int32_t jpdfium_doc_verify_roundtrip(int64_t docHandle) JPDFIUM_NOEXCEPT {
    try {
        DocWrapper* dw = decodeDoc(docHandle);
        if (!dw || !dw->core->doc) return JPDFIUM_ERR_INVALID;
        if (!documentRoundTrips(dw->core->doc, false)) {
            ++dw->core->generation;
            return JPDFIUM_ERR_CONTENT_MUTATED;
        }
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}
