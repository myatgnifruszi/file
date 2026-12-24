#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <propidl.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "viewer plugins.h"
// Types and prototypes only. Nothing is linked against FFmpeg.
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
}

// Exports a function from the DLL (replaces the .def file; build with -Wl,--kill-at).
#define PLUGIN_EXPORT extern "C" __declspec(dllexport)

#define TEXT_OF2(x) #x
#define TEXT_OF(x) TEXT_OF2(x)

// ================================================================ Settings

static const UINT kCounterMs = 100; // counter hides after this idle time
static const UINT kTopMs = 250; // [TOPMOST] how often the topmost state is re-applied
static const size_t kCacheMB = 512; // memory for extracted pages
static const size_t kAnimMB = 256; // decoded frames kept per animated WebP
static const size_t kMaxFileBytes = 256u * 1024 * 1024; // largest single image file
static const size_t kProbeBytes = 256u * 1024; // first read when probing a file
static const int kBackColor = COLOR_BTNFACE; // fills any space around an image

static HINSTANCE g_module;
static const wchar_t kClass[] = L"DOpusImageViewer";
static const wchar_t kZoomClass[] = L"DOpusImageViewerZoom";
static const wchar_t kHostClass[] = L"dopus.viewpicframe"; // [TOPMOST]
static const UINT kPageReady = WM_APP + 1;
static const UINT kTurnFile = WM_APP + 2; // wParam = DVIEWERACTION_PREV or _NEXT
static const UINT_PTR kCounterTimer = 1;
static const UINT_PTR kAnimTimer = 2;
static const UINT_PTR kTopTimer = 3; // [TOPMOST]

// {C4A7D2E1-5B38-4A9C-9E64-1F0B7A83D516}
static const GUID kPluginGuid =
    { 0xc4a7d2e1, 0x5b38, 0x4a9c, { 0x9e, 0x64, 0x1f, 0x0b, 0x7a, 0x83, 0xd5, 0x16 } };

static int Width(const RECT& r) { return r.right - r.left; }
static int Height(const RECT& r) { return r.bottom - r.top; }

// ================================================================ File types

static bool IsZip(const wchar_t* path)
{
    return lstrcmpiW(PathFindExtensionW(path), L".zip") == 0;
}

// Formats the plugin can decode, both as standalone files and as ZIP entries.
static bool IsSupportedImage(const wchar_t* path)
{
    const wchar_t* ext = PathFindExtensionW(path);
    for (const wchar_t* e : { L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".webp",
                              L".jxl", L".gif" })
        if (lstrcmpiW(ext, e) == 0) return true;
    return false;
}

// Reads up to 'limit' bytes from the start of a file.
// Returns the total file size, or 0 on failure. The file is closed again at once.
static long long ReadStart(const wchar_t* path, std::vector<BYTE>& data, size_t limit)
{
    HANDLE file = CreateFileW(path, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 0;
    std::unique_ptr<void, BOOL (WINAPI*)(HANDLE)> guard(file, CloseHandle);

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) return 0;

    size_t count = (size_t)std::min<long long>(size.QuadPart, (long long)limit);
    data.resize(count);
    DWORD got = 0;
    if (!ReadFile(file, data.data(), (DWORD)count, &got, nullptr) || got != count) return 0;
    return size.QuadPart;
}

// ================================================================ Libraries

// Loads a DLL from a folder below the plugin's own folder (codec\ by default).
// The altered search path makes its companion DLLs resolve from that folder too.
static HMODULE LoadLocal(const wchar_t* name, const wchar_t* folder = L"codec\\")
{
    wchar_t module[32768] = {};
    GetModuleFileNameW(g_module, module, 32768);
    std::wstring path = module;
    path.erase(path.find_last_of(L"\\/") + 1);
    path += folder;
    path += name;
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

// Returns the first codec DLL that loads and really exports the wanted function.
static HMODULE LoadAnyLocal(std::initializer_list<const wchar_t*> names, const char* required)
{
    for (const wchar_t* name : names) {
        HMODULE dll = LoadLocal(name);
        if (!dll) continue;
        if (GetProcAddress(dll, required)) return dll;
        FreeLibrary(dll);
    }
    return nullptr;
}

template <class T>
static void Bind(HMODULE dll, T& fn, const char* name)
{
    fn = dll ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name)))
             : nullptr;
}

// ================================================================ Image libraries

struct PngImage {
    void* opaque;
    uint32_t version, width, height, format, flags, colormap_entries, warning_or_error;
    char message[64];
};
struct JxlFormat {
    uint32_t num_channels;
    int data_type, endianness;
    size_t align;
};
struct JxlInfo {
    int have_container;
    uint32_t xsize, ysize;
    uint8_t rest[1024];
};
typedef int (*JxlRunner)(void*, void*, void*, void*, uint32_t, uint32_t);

// libwebpdemux animation ABI
static const int kDemuxAbi = 0x0107; // WEBP_DEMUX_ABI_VERSION
static const int kWebpBgra = 3; // MODE_BGRA
struct WebpData {
    const uint8_t* bytes;
    size_t size;
};
struct WebpAnimOptions {
    int color_mode, use_threads;
    uint32_t padding[7];
};
struct WebpAnimInfo {
    uint32_t canvas_width, canvas_height, loop_count, bgcolor, frame_count;
    uint32_t pad[4];
};

struct Codecs {
    void* (*tjInit)();
    int (*tjHeader)(void*, const unsigned char*, unsigned long, int*, int*, int*, int*);
    int (*tjDecode)(void*, const unsigned char*, unsigned long, unsigned char*,
                    int, int, int, int, int);
    int (*tjErrorCode)(void*);
    int (*tjDestroy)(void*);
    int (*pngBegin)(PngImage*, const void*, size_t);
    int (*pngFinish)(PngImage*, const void*, void*, int32_t, void*);
    void (*pngFree)(PngImage*);
    int (*webpInfo)(const uint8_t*, size_t, int*, int*);
    uint8_t* (*webpDecode)(const uint8_t*, size_t, uint8_t*, size_t, int);
    int (*animOptions)(WebpAnimOptions*, int);
    void* (*animNew)(const WebpData*, const WebpAnimOptions*, int);
    int (*animInfo)(const void*, WebpAnimInfo*);
    int (*animNext)(void*, uint8_t**, int*);
    int (*animMore)(const void*);
    void (*animReset)(void*);
    void (*animDelete)(void*);
    void* (*jxlCreate)(const void*);
    void (*jxlDestroy)(void*);
    int (*jxlSubscribe)(void*, int);
    int (*jxlSetRunner)(void*, JxlRunner, void*);
    int (*jxlSetInput)(void*, const uint8_t*, size_t);
    void (*jxlCloseInput)(void*);
    int (*jxlProcess)(void*);
    int (*jxlGetInfo)(const void*, JxlInfo*);
    int (*jxlOutSize)(const void*, const JxlFormat*, size_t*);
    int (*jxlSetOut)(void*, const JxlFormat*, void*, size_t);
    JxlRunner jxlRunner;
    void* (*jxlRunnerCreate)(const void*, size_t);
    void (*jxlRunnerDestroy)(void*);
    size_t (*jxlThreads)();
    // FFmpeg
    decltype(&::avcodec_find_decoder) avFindDecoder;
    decltype(&::avcodec_alloc_context3) avAllocContext;
    decltype(&::avcodec_open2) avOpen;
    decltype(&::avcodec_send_packet) avSendPacket;
    decltype(&::avcodec_receive_frame) avReceiveFrame;
    decltype(&::avcodec_free_context) avFreeContext;
    decltype(&::av_packet_alloc) avPacketAlloc;
    decltype(&::av_new_packet) avNewPacket;
    decltype(&::av_packet_unref) avPacketUnref;
    decltype(&::av_packet_free) avPacketFree;
    decltype(&::av_frame_alloc) avFrameAlloc;
    decltype(&::av_frame_unref) avFrameUnref;
    decltype(&::av_frame_free) avFrameFree;

    bool HasFFmpeg() const
    {
        return avFindDecoder && avAllocContext && avOpen && avSendPacket &&
               avReceiveFrame && avFreeContext && avPacketAlloc && avNewPacket &&
               avPacketUnref && avPacketFree && avFrameAlloc && avFrameUnref && avFrameFree;
    }

    Codecs()
    {
        HMODULE jpeg = LoadAnyLocal({ L"libturbojpeg.dll", L"libjpeg-8.dll" },
                                    "tjInitDecompress");
        Bind(jpeg, tjInit, "tjInitDecompress");
        Bind(jpeg, tjHeader, "tjDecompressHeader3");
        Bind(jpeg, tjDecode, "tjDecompress2");
        Bind(jpeg, tjErrorCode, "tjGetErrorCode");
        Bind(jpeg, tjDestroy, "tjDestroy");

        HMODULE png = LoadAnyLocal({ L"libpng16.dll", L"libpng16-16.dll" },
                                   "png_image_begin_read_from_memory");
        Bind(png, pngBegin, "png_image_begin_read_from_memory");
        Bind(png, pngFinish, "png_image_finish_read");
        Bind(png, pngFree, "png_image_free");

        HMODULE webp = LoadAnyLocal(
            { L"libwebp.dll", L"libwebp-7.dll", L"libwebpdecoder-3.dll" }, "WebPGetInfo");
        Bind(webp, webpInfo, "WebPGetInfo");
        Bind(webp, webpDecode, "WebPDecodeBGRAInto");

        HMODULE demux = LoadAnyLocal({ L"libwebpdemux.dll", L"libwebpdemux-2.dll" },
                                     "WebPAnimDecoderNewInternal");
        Bind(demux, animOptions, "WebPAnimDecoderOptionsInitInternal");
        Bind(demux, animNew, "WebPAnimDecoderNewInternal");
        Bind(demux, animInfo, "WebPAnimDecoderGetInfo");
        Bind(demux, animNext, "WebPAnimDecoderGetNext");
        Bind(demux, animMore, "WebPAnimDecoderHasMoreFrames");
        Bind(demux, animReset, "WebPAnimDecoderReset");
        Bind(demux, animDelete, "WebPAnimDecoderDelete");

        HMODULE jxl = LoadAnyLocal({ L"jxl.dll", L"libjxl.dll" }, "JxlDecoderCreate");
        Bind(jxl, jxlCreate, "JxlDecoderCreate");
        Bind(jxl, jxlDestroy, "JxlDecoderDestroy");
        Bind(jxl, jxlSubscribe, "JxlDecoderSubscribeEvents");
        Bind(jxl, jxlSetRunner, "JxlDecoderSetParallelRunner");
        Bind(jxl, jxlSetInput, "JxlDecoderSetInput");
        Bind(jxl, jxlCloseInput, "JxlDecoderCloseInput");
        Bind(jxl, jxlProcess, "JxlDecoderProcessInput");
        Bind(jxl, jxlGetInfo, "JxlDecoderGetBasicInfo");
        Bind(jxl, jxlOutSize, "JxlDecoderImageOutBufferSize");
        Bind(jxl, jxlSetOut, "JxlDecoderSetImageOutBuffer");

        HMODULE threads = LoadAnyLocal({ L"jxl_threads.dll", L"libjxl_threads.dll" },
                                       "JxlThreadParallelRunner");
        Bind(threads, jxlRunner, "JxlThreadParallelRunner");
        Bind(threads, jxlRunnerCreate, "JxlThreadParallelRunnerCreate");
        Bind(threads, jxlRunnerDestroy, "JxlThreadParallelRunnerDestroy");
        Bind(threads, jxlThreads, "JxlThreadParallelRunnerDefaultNumWorkerThreads");

        // The DLL names follow the major versions of the headers used to build.
        HMODULE util = LoadAnyLocal(
            { L"avutil-" TEXT_OF(LIBAVUTIL_VERSION_MAJOR) L".dll" }, "av_frame_alloc");
        Bind(util, avFrameAlloc, "av_frame_alloc");
        Bind(util, avFrameUnref, "av_frame_unref");
        Bind(util, avFrameFree, "av_frame_free");

        HMODULE codec = LoadAnyLocal(
            { L"avcodec-" TEXT_OF(LIBAVCODEC_VERSION_MAJOR) L".dll" },
            "avcodec_find_decoder");
        Bind(codec, avFindDecoder, "avcodec_find_decoder");
        Bind(codec, avAllocContext, "avcodec_alloc_context3");
        Bind(codec, avOpen, "avcodec_open2");
        Bind(codec, avSendPacket, "avcodec_send_packet");
        Bind(codec, avReceiveFrame, "avcodec_receive_frame");
        Bind(codec, avFreeContext, "avcodec_free_context");
        Bind(codec, avPacketAlloc, "av_packet_alloc");
        Bind(codec, avNewPacket, "av_new_packet");
        Bind(codec, avPacketUnref, "av_packet_unref");
        Bind(codec, avPacketFree, "av_packet_free");
    }
};

static const Codecs& GetCodecs()
{
    static Codecs codecs;
    return codecs;
}

// ================================================================ Images

struct Image {
    int width = 0, height = 0;
    std::vector<BYTE> pixels; // top-down BGRA

    bool Allocate(long long w, long long h)
    {
        if (w <= 0 || h <= 0 || w > 65535 || h > 65535 || w * h > 100000000LL) return false;
        width = (int)w;
        height = (int)h;
        pixels.resize((size_t)(w * h) * 4);
        return true;
    }
};

// Puts transparency on white.
static void FlattenAlpha(Image& img)
{
    for (size_t i = 0; i < img.pixels.size(); i += 4) {
        int a = img.pixels[i + 3];
        if (a == 255) continue;
        for (int k = 0; k < 3; ++k)
            img.pixels[i + k] = (BYTE)(img.pixels[i + k] * a / 255 + 255 - a);
        img.pixels[i + 3] = 255;
    }
}

// ================================================================ GIF (libavcodec)

// The bytes of one frame: its extension blocks plus its image block.
struct GifFrame {
    size_t begin, end;
    UINT delay; // milliseconds, exactly as stored in the file
};

static bool SkipSubBlocks(const BYTE* d, size_t n, size_t& p)
{
    while (p < n) {
        size_t length = d[p++];
        if (!length) return true;
        if (length > n - p) break;
        p += length;
    }
    return false;
}

// Finds frame boundaries, delays and the loop count. No pixels are decoded.
static bool IndexGif(const std::vector<BYTE>& data, std::vector<GifFrame>& frames,
                     uint32_t& plays, const volatile bool& stop)
{
    const BYTE* d = data.data();
    const size_t n = data.size();
    if (n < 13 || (memcmp(d, "GIF87a", 6) != 0 && memcmp(d, "GIF89a", 6) != 0))
        return false;

    size_t p = 13;
    if (d[10] & 0x80) p += (size_t)3 << ((d[10] & 7) + 1); // global color table

    size_t begin = 0; // the first packet includes the file header
    UINT delay = 0;
    plays = 1; // without a loop extension, play once

    while (p < n && !stop) {
        BYTE type = d[p++];
        if (type == 0x21) { // extension
            if (p >= n) break;
            BYTE label = d[p++];
            if (label == 0xF9 && p + 5 <= n && d[p] >= 4) {
                delay = (d[p + 2] | (d[p + 3] << 8)) * 10;
            } else if (label == 0xFF && p + 12 <= n && d[p] == 11 &&
                       (memcmp(d + p + 1, "NETSCAPE2.0", 11) == 0 ||
                        memcmp(d + p + 1, "ANIMEXTS1.0", 11) == 0)) {
                size_t q = p + 12;
                if (q + 4 <= n && d[q] >= 3 && (d[q + 1] & 7) == 1) {
                    uint32_t repeats = d[q + 2] | (d[q + 3] << 8);
                    plays = repeats ? repeats + 1 : 0;
                }
            }
            if (!SkipSubBlocks(d, n, p)) break;
        } else if (type == 0x2C) { // image
            if (p + 9 > n) break;
            BYTE packed = d[p + 8];
            p += 9;
            if (packed & 0x80) p += (size_t)3 << ((packed & 7) + 1); // local color table
            if (p >= n) break;
            ++p; // LZW minimum code size
            if (!SkipSubBlocks(d, n, p)) {
                // Keep a truncated first frame, but drop truncated later frames.
                if (frames.empty()) frames.push_back({ begin, n, delay });
                break;
            }
            frames.push_back({ begin, p, delay });
            begin = p;
            delay = 0;
        } else {
            break; // trailer or invalid data
        }
    }
    return !stop && !frames.empty();
}

// Decodes one frame at a time. libavcodec keeps the composited canvas.
struct GifPlayer {
    std::shared_ptr<std::vector<BYTE>> data;
    std::vector<GifFrame> frames;
    Image canvas; // the most recently decoded frame
    uint32_t plays = 1; // 0 = forever
    size_t next = 0; // index of the next frame to decode

    AVCodecContext* context = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;

    GifPlayer() = default;
    GifPlayer(const GifPlayer&) = delete;
    GifPlayer& operator=(const GifPlayer&) = delete;

    ~GifPlayer()
    {
        const Codecs& c = GetCodecs();
        if (frame) c.avFrameFree(&frame);
        if (packet) c.avPacketFree(&packet);
        if (context) c.avFreeContext(&context);
    }

    // Prepares the decoder and decodes frame 0.
    bool Open(std::shared_ptr<std::vector<BYTE>> bytes, const volatile bool& stop)
    {
        const Codecs& c = GetCodecs();
        if (!c.HasFFmpeg()) return false;
        data = std::move(bytes);
        if (!IndexGif(*data, frames, plays, stop)) return false;

        const AVCodec* codec = c.avFindDecoder(AV_CODEC_ID_GIF);
        if (!codec) return false;
        context = c.avAllocContext(codec);
        if (!context) return false;
        context->thread_count = 1; // one packet in, one frame out
        if (c.avOpen(context, codec, nullptr) < 0) return false;

        packet = c.avPacketAlloc();
        frame = c.avFrameAlloc();
        return packet && frame && Step(stop);
    }

    // Decodes frame 'next' into the canvas. Frame 0 resets the decoder's canvas.
    bool Step(const volatile bool& stop)
    {
        const Codecs& c = GetCodecs();
        if (stop || next >= frames.size()) return false;

        const GifFrame& f = frames[next];
        if (c.avNewPacket(packet, (int)(f.end - f.begin)) < 0) return false; // adds padding
        memcpy(packet->data, data->data() + f.begin, f.end - f.begin);
        int sent = c.avSendPacket(context, packet);
        c.avPacketUnref(packet);
        if (sent < 0 || c.avReceiveFrame(context, frame) < 0) return false;

        // The GIF decoder outputs BGRA on Windows, so no conversion is needed.
        bool ok = frame->format == AV_PIX_FMT_BGRA &&
                  canvas.Allocate(frame->width, frame->height);
        if (ok) {
            const size_t row = (size_t)canvas.width * 4;
            for (int y = 0; y < canvas.height; ++y)
                memcpy(&canvas.pixels[y * row],
                       frame->data[0] + (ptrdiff_t)y * frame->linesize[0], row);
        }
        c.avFrameUnref(frame);
        if (!ok) return false;

        FlattenAlpha(canvas);
        ++next;
        return !stop;
    }
};

// ================================================================ Pictures

struct Picture {
    Image full; // the image, or frame 0 of an animation
    Image fit; // downscaled copy; empty if the image already fits
    std::vector<Image> rest; // animated WebP frames 1..n-1
    std::vector<UINT> delays; // animated WebP, one per frame, in milliseconds
    std::shared_ptr<GifPlayer> gif; // set for animated GIFs only
    uint32_t loops = 0; // 0 = forever

    bool Animated() const { return gif || !rest.empty(); }
    size_t FrameCount() const { return gif ? gif->frames.size() : rest.size() + 1; }
    UINT Delay(size_t i) const { return gif ? gif->frames[i].delay : delays[i]; }
};

// ================================================================ Decoding

// Scale at which the image exactly fits inside a w x h box.
static double FitScale(const Image& img, int w, int h)
{
    return std::min((double)w / img.width, (double)h / img.height);
}

// Scale at which the image completely covers a w x h box.
static double CoverScale(const Image& img, int w, int h)
{
    return std::max((double)w / img.width, (double)h / img.height);
}

// Image size at the given scale, rounded, at least 1 x 1.
static SIZE Scaled(const Image& img, double scale)
{
    return { std::max(1L, (LONG)(img.width * scale + 0.5)),
             std::max(1L, (LONG)(img.height * scale + 0.5)) };
}

static bool DecodeJpeg(const std::vector<BYTE>& data, Image& img)
{
    const Codecs& c = GetCodecs();
    if (!c.tjInit || !c.tjHeader || !c.tjDecode || !c.tjDestroy) return false;
    std::unique_ptr<void, int (*)(void*)> tj(c.tjInit(), c.tjDestroy);
    if (!tj) return false;

    int w = 0, h = 0, sub = 0, space = 0;
    if (c.tjHeader(tj.get(), data.data(), (unsigned long)data.size(),
                   &w, &h, &sub, &space) != 0 || !img.Allocate(w, h))
        return false;

    bool cmyk = space == 3 || space == 4; // CMYK or YCCK
    if (c.tjDecode(tj.get(), data.data(), (unsigned long)data.size(), img.pixels.data(),
                   w, w * 4, h, cmyk ? 11 /* CMYK */ : 8 /* BGRA */, 0) != 0) {
        // Keep images that only raised a warning, such as slightly truncated files.
        if (!c.tjErrorCode || c.tjErrorCode(tj.get()) != 0) return false;
    }

    if (cmyk) { // assumes the usual inverted (Adobe) CMYK
        for (size_t i = 0; i < img.pixels.size(); i += 4) {
            BYTE* p = &img.pixels[i];
            int k = p[3];
            int r = p[0] * k / 255, g = p[1] * k / 255, b = p[2] * k / 255;
            p[0] = (BYTE)b;
            p[1] = (BYTE)g;
            p[2] = (BYTE)r;
            p[3] = 255;
        }
    }
    return true;
}

// Calls png_image_free on every exit path. Calling it twice is harmless.
struct PngGuard {
    PngImage* png;
    void (*release)(PngImage*);
    ~PngGuard() { release(png); }
};

static bool DecodePng(const std::vector<BYTE>& data, Image& img)
{
    const Codecs& c = GetCodecs();
    if (!c.pngBegin || !c.pngFinish || !c.pngFree) return false;
    PngImage png = {};
    png.version = 1;
    PngGuard guard = { &png, c.pngFree };
    if (!c.pngBegin(&png, data.data(), data.size())) return false;
    png.format = 0x13; // PNG_FORMAT_BGRA
    return img.Allocate(png.width, png.height) &&
           c.pngFinish(&png, nullptr, img.pixels.data(), 0, nullptr) != 0;
}

static bool DecodeAnimatedWebp(const std::vector<BYTE>& data, Picture& pic,
                               const volatile bool& stop)
{
    const Codecs& c = GetCodecs();
    if (!c.animOptions || !c.animNew || !c.animInfo || !c.animNext || !c.animMore ||
        !c.animDelete)
        return false;

    WebpAnimOptions options = {};
    if (!c.animOptions(&options, kDemuxAbi)) return false;
    options.color_mode = kWebpBgra;

    WebpData source = { data.data(), data.size() };
    std::unique_ptr<void, void (*)(void*)> dec(c.animNew(&source, &options, kDemuxAbi),
                                               c.animDelete);
    WebpAnimInfo info = {};
    if (!dec || !c.animInfo(dec.get(), &info)) return false;

    int previous = 0;
    size_t used = 0;
    while (c.animMore(dec.get())) {
        if (stop) return false;
        uint8_t* canvas = nullptr;
        int timestamp = 0; // time at which this frame ends
        if (!c.animNext(dec.get(), &canvas, &timestamp)) break;

        Image frame;
        if (!frame.Allocate(info.canvas_width, info.canvas_height)) return false;
        // Very long animations loop over the frames that fit in the budget.
        if (used && used + frame.pixels.size() > (kAnimMB << 20)) break;
        memcpy(frame.pixels.data(), canvas, frame.pixels.size());
        FlattenAlpha(frame);
        used += frame.pixels.size();

        int delay = timestamp - previous;
        previous = timestamp;
        pic.delays.push_back(delay > 10 ? (UINT)delay : 100u);
        if (pic.full.pixels.empty()) pic.full = std::move(frame);
        else pic.rest.push_back(std::move(frame));
    }
    pic.loops = info.loop_count;
    return !pic.full.pixels.empty();
}

static bool DecodeWebp(const std::vector<BYTE>& data, Picture& pic, const volatile bool& stop)
{
    const Codecs& c = GetCodecs();
    int w = 0, h = 0;
    if (c.webpInfo && c.webpDecode && c.webpInfo(data.data(), data.size(), &w, &h) &&
        pic.full.Allocate(w, h) &&
        c.webpDecode(data.data(), data.size(), pic.full.pixels.data(),
                     pic.full.pixels.size(), w * 4) != nullptr) {
        FlattenAlpha(pic.full);
        return true;
    }
    pic.full = Image(); // the simple API rejects animations
    return DecodeAnimatedWebp(data, pic, stop);
}

static bool DecodeGif(const std::shared_ptr<std::vector<BYTE>>& data, Picture& pic,
                      const volatile bool& stop)
{
    auto player = std::make_shared<GifPlayer>();
    if (!player->Open(data, stop)) return false;
    pic.full = player->canvas;
    pic.loops = player->plays;
    if (player->frames.size() > 1) pic.gif = player;
    return !stop;
}

static bool DecodeJxl(const std::vector<BYTE>& data, Image& img)
{
    const Codecs& c = GetCodecs();
    if (!c.jxlCreate || !c.jxlDestroy || !c.jxlSubscribe || !c.jxlSetInput ||
        !c.jxlCloseInput || !c.jxlProcess || !c.jxlGetInfo || !c.jxlOutSize || !c.jxlSetOut)
        return false;

    // Declared before the decoder, so it is destroyed after it.
    std::unique_ptr<void, void (*)(void*)> runner(nullptr, c.jxlRunnerDestroy);
    std::unique_ptr<void, void (*)(void*)> dec(c.jxlCreate(nullptr), c.jxlDestroy);
    if (!dec) return false;

    if (c.jxlSetRunner && c.jxlRunner && c.jxlRunnerCreate && c.jxlRunnerDestroy &&
        c.jxlThreads) {
        runner.reset(c.jxlRunnerCreate(nullptr, c.jxlThreads()));
        if (runner) c.jxlSetRunner(dec.get(), c.jxlRunner, runner.get());
    }

    const JxlFormat format = { 4, 2 /* uint8 */, 0, 0 };
    if (c.jxlSubscribe(dec.get(), 0x40 | 0x1000) != 0 ||
        c.jxlSetInput(dec.get(), data.data(), data.size()) != 0)
        return false;
    c.jxlCloseInput(dec.get());

    for (;;) {
        int status = c.jxlProcess(dec.get());
        if (status == 0x40) { // basic info
            JxlInfo info = {};
            if (c.jxlGetInfo(dec.get(), &info) != 0 || !img.Allocate(info.xsize, info.ysize))
                return false;
        } else if (status == 5) { // needs output buffer
            size_t size = 0;
            if (c.jxlOutSize(dec.get(), &format, &size) != 0 || size != img.pixels.size() ||
                c.jxlSetOut(dec.get(), &format, img.pixels.data(), size) != 0)
                return false;
        } else if (status == 0x1000) { // full image
            break;
        } else {
            return false;
        }
    }
    for (size_t i = 0; i < img.pixels.size(); i += 4) // RGBA to BGRA
        std::swap(img.pixels[i], img.pixels[i + 2]);
    return true;
}

// Area-averaging downscale. Requires dst to be no larger than src in either direction.
// Horizontally, a source pixel is dst.width units wide and a destination pixel
// src.width units wide (likewise vertically), so all weights are exact integers.
static bool Downscale(const Image& src, Image& dst, const volatile bool& stop)
{
    const uint64_t sw = src.width, sh = src.height, dw = dst.width, dh = dst.height;
    const uint64_t total = sw * sh;
    std::vector<uint32_t> row((size_t)dw * 4);
    std::vector<uint64_t> sum((size_t)dw * 4, 0);
    size_t dy = 0;

    for (uint64_t sy = 0; sy < sh; ++sy) {
        if (stop) return false;

        std::fill(row.begin(), row.end(), 0u);
        const BYTE* p = &src.pixels[(size_t)(sy * sw * 4)];
        size_t dx = 0;
        for (uint64_t sx = 0; sx < sw; ++sx, p += 4) {
            uint64_t begin = sx * dw, end = begin + dw, edge = (dx + 1) * sw;
            uint32_t first = (uint32_t)(std::min(end, edge) - begin);
            for (int k = 0; k < 4; ++k) row[dx * 4 + k] += p[k] * first;
            if (end >= edge) {
                ++dx;
                uint32_t second = (uint32_t)(end - edge);
                if (second)
                    for (int k = 0; k < 4; ++k) row[dx * 4 + k] += p[k] * second;
            }
        }

        uint64_t begin = sy * dh, end = begin + dh, edge = (dy + 1) * sh;
        uint64_t first = std::min(end, edge) - begin;
        for (size_t i = 0; i < sum.size(); ++i) sum[i] += row[i] * first;
        if (end >= edge) {
            BYTE* out = &dst.pixels[dy * (size_t)dw * 4];
            uint64_t second = end - edge;
            for (size_t i = 0; i < sum.size(); ++i) {
                out[i] = (BYTE)((sum[i] + total / 2) / total);
                sum[i] = row[i] * second;
            }
            ++dy;
        }
    }
    return true;
}

static void Shrink(Picture& pic, int boxW, int boxH, const volatile bool& stop)
{
    if (pic.Animated()) return; // animations are drawn from the full frames
    const Image& src = pic.full;
    double scale = FitScale(src, boxW, boxH);
    if (scale >= 1.0) return;
    SIZE size = Scaled(src, scale);

    if (!pic.fit.Allocate(size.cx, size.cy) || !Downscale(src, pic.fit, stop))
        pic.fit = Image();
}

static bool Decode(const std::shared_ptr<std::vector<BYTE>>& bytes, Picture& pic,
                   const volatile bool& stop)
{
    const std::vector<BYTE>& data = *bytes;
    if (data.size() < 12) return false;
    const BYTE* d = data.data();

    if (d[0] == 0xFF && d[1] == 0xD8)
        return DecodeJpeg(data, pic.full);
    if (memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0)
        return DecodeWebp(data, pic, stop);
    if (memcmp(d, "GIF8", 4) == 0)
        return DecodeGif(bytes, pic, stop); // flattens each frame itself

    bool ok = false;
    if (memcmp(d, "\x89PNG", 4) == 0)
        ok = DecodePng(data, pic.full);
    else if ((d[0] == 0xFF && d[1] == 0x0A) || memcmp(d, "\0\0\0\x0CJXL ", 8) == 0)
        ok = DecodeJxl(data, pic.full);
    if (ok) FlattenAlpha(pic.full);
    return ok;
}

// ================================================================ 7-Zip interfaces

#define SEVENZIP_IID(name, group, id) \
    static const GUID name = { 0x23170f69, 0x40c1, 0x278a, { 0, 0, 0, group, 0, id, 0, 0 } }

SEVENZIP_IID(IID_SeqInStream, 3, 0x01);
SEVENZIP_IID(IID_SeqOutStream, 3, 0x02);
SEVENZIP_IID(IID_InStream_, 3, 0x03);
SEVENZIP_IID(IID_Progress_, 0, 0x05);
SEVENZIP_IID(IID_InArchive_, 6, 0x60);
SEVENZIP_IID(IID_ExtractCallback_, 6, 0x20);

struct ISeqInStream : IUnknown {
    STDMETHOD(Read)(void* data, UINT32 size, UINT32* processed) = 0;
};
struct IInStream_ : ISeqInStream {
    STDMETHOD(Seek)(INT64 offset, UINT32 origin, UINT64* position) = 0;
};
struct ISeqOutStream : IUnknown {
    STDMETHOD(Write)(const void* data, UINT32 size, UINT32* processed) = 0;
};
struct IProgress_ : IUnknown {
    STDMETHOD(SetTotal)(UINT64 total) = 0;
    STDMETHOD(SetCompleted)(const UINT64* done) = 0;
};
struct IExtractCallback_ : IProgress_ {
    STDMETHOD(GetStream)(UINT32 index, ISeqOutStream** out, INT32 mode) = 0;
    STDMETHOD(PrepareOperation)(INT32 mode) = 0;
    STDMETHOD(SetOperationResult)(INT32 result) = 0;
};
struct IInArchive_ : IUnknown {
    STDMETHOD(Open)(IInStream_* stream, const UINT64* maxCheck, IUnknown* callback) = 0;
    STDMETHOD(Close)() = 0;
    STDMETHOD(GetNumberOfItems)(UINT32* count) = 0;
    STDMETHOD(GetProperty)(UINT32 index, PROPID id, PROPVARIANT* value) = 0;
    STDMETHOD(Extract)(const UINT32* indices, UINT32 count, INT32 test,
                       IExtractCallback_* callback) = 0;
    STDMETHOD(GetArchiveProperty)(PROPID id, PROPVARIANT* value) = 0;
    STDMETHOD(GetNumberOfProperties)(UINT32* count) = 0;
    STDMETHOD(GetPropertyInfo)(UINT32 i, BSTR* name, PROPID* id, VARTYPE* type) = 0;
    STDMETHOD(GetNumberOfArchiveProperties)(UINT32* count) = 0;
    STDMETHOD(GetArchivePropertyInfo)(UINT32 i, BSTR* name, PROPID* id, VARTYPE* type) = 0;
};

template <class I>
struct ComObject : I {
    LONG refs = 1;
    virtual ~ComObject() {}
    virtual bool Supports(REFIID iid) = 0;
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == IID_IUnknown || Supports(iid)) {
            *out = static_cast<I*>(this);
            this->AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        ULONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
};

struct FileStream : ComObject<IInStream_> {
    HANDLE file;
    explicit FileStream(const wchar_t* path)
    {
        file = CreateFileW(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    }
    ~FileStream() override { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
    bool Supports(REFIID iid) override { return iid == IID_InStream_ || iid == IID_SeqInStream; }
    STDMETHODIMP Read(void* data, UINT32 size, UINT32* processed) override
    {
        DWORD got = 0;
        BOOL ok = ReadFile(file, data, size, &got, nullptr);
        if (processed) *processed = got;
        return ok ? S_OK : E_FAIL;
    }
    STDMETHODIMP Seek(INT64 offset, UINT32 origin, UINT64* position) override
    {
        LARGE_INTEGER move, result;
        move.QuadPart = offset;
        if (!SetFilePointerEx(file, move, &result, origin)) return E_FAIL;
        if (position) *position = result.QuadPart;
        return S_OK;
    }
};

struct MemoryStream : ComObject<ISeqOutStream> {
    std::vector<BYTE> data;
    bool Supports(REFIID iid) override { return iid == IID_SeqOutStream; }
    STDMETHODIMP Write(const void* src, UINT32 size, UINT32* processed) override
    {
        if (data.size() + size > kMaxFileBytes) return E_OUTOFMEMORY;
        const BYTE* p = static_cast<const BYTE*>(src);
        try { data.insert(data.end(), p, p + size); }
        catch (...) { return E_OUTOFMEMORY; }
        if (processed) *processed = size;
        return S_OK;
    }
};

// ================================================================ ZIP archive

typedef HRESULT(WINAPI* CreateObjectFn)(const GUID*, const GUID*, void**);

static CreateObjectFn LoadSevenZip()
{
    CreateObjectFn fn;
    Bind(LoadLocal(L"7z.dll"), fn, "CreateObject"); // codec\ only
    return fn;
}

struct Entry {
    UINT32 index;
    std::wstring name;
};

struct Archive {
    IInArchive_* handler = nullptr;
    std::vector<Entry> pages;

    ~Archive()
    {
        if (handler) {
            handler->Close();
            handler->Release();
        }
    }

    bool Open(const wchar_t* path)
    {
        if (!IsZip(path)) return false;
        static CreateObjectFn create = LoadSevenZip();
        if (!create) return false;

        const GUID clsid = { 0x23170f69, 0x40c1, 0x278a,
                             { 0x10, 0, 0, 0x01, 0x10, 0x01, 0, 0 } };
        if (create(&clsid, &IID_InArchive_, reinterpret_cast<void**>(&handler)) != S_OK)
            return false;

        FileStream* stream = new FileStream(path);
        const UINT64 maxCheck = 1 << 23;
        bool ok = stream->file != INVALID_HANDLE_VALUE &&
                  handler->Open(stream, &maxCheck, nullptr) == S_OK;
        stream->Release();
        if (!ok) return false;

        UINT32 count = 0;
        handler->GetNumberOfItems(&count);
        for (UINT32 i = 0; i < count; ++i) {
            PROPVARIANT name = {}, isDir = {};
            handler->GetProperty(i, 3 /* path */, &name);
            handler->GetProperty(i, 6 /* folder */, &isDir);
            bool folder = isDir.vt == VT_BOOL && isDir.boolVal != VARIANT_FALSE;
            if (!folder && name.vt == VT_BSTR && name.bstrVal &&
                !wcsstr(name.bstrVal, L"__MACOSX") && IsSupportedImage(name.bstrVal))
                pages.push_back({ i, name.bstrVal });
            PropVariantClear(&name);
            PropVariantClear(&isDir);
        }
        std::sort(pages.begin(), pages.end(), [](const Entry& a, const Entry& b) {
            return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
        });
        return !pages.empty();
    }
};

// ================================================================ Dimension probe

// Extracts a single entry into memory, without needing a Session.
struct ProbeExtractor : ComObject<IExtractCallback_> {
    UINT32 target;
    MemoryStream* out;
    INT32 result = -1;

    explicit ProbeExtractor(UINT32 index) : target(index), out(new MemoryStream) {}
    ~ProbeExtractor() override { out->Release(); }
    bool Supports(REFIID iid) override
    {
        return iid == IID_ExtractCallback_ || iid == IID_Progress_;
    }
    STDMETHODIMP SetTotal(UINT64) override { return S_OK; }
    STDMETHODIMP SetCompleted(const UINT64*) override { return S_OK; }
    STDMETHODIMP GetStream(UINT32 index, ISeqOutStream** stream, INT32 mode) override
    {
        *stream = nullptr;
        if (mode == 0 && index == target) {
            out->AddRef();
            *stream = out;
        }
        return S_OK;
    }
    STDMETHODIMP PrepareOperation(INT32) override { return S_OK; }
    STDMETHODIMP SetOperationResult(INT32 value) override
    {
        result = value;
        return S_OK;
    }
};

static bool ProbeJpeg(const std::vector<BYTE>& data, long long& w, long long& h)
{
    const Codecs& c = GetCodecs();
    if (!c.tjInit || !c.tjHeader || !c.tjDestroy) return false;
    void* tj = c.tjInit();
    if (!tj) return false;
    int width = 0, height = 0, sub = 0, space = 0;
    bool ok = c.tjHeader(tj, data.data(), (unsigned long)data.size(),
                         &width, &height, &sub, &space) == 0;
    c.tjDestroy(tj);
    w = width;
    h = height;
    return ok;
}

static bool ProbePng(const std::vector<BYTE>& data, long long& w, long long& h)
{
    const Codecs& c = GetCodecs();
    if (!c.pngBegin || !c.pngFree) return false;
    PngImage png = {};
    png.version = 1;
    PngGuard guard = { &png, c.pngFree };
    if (!c.pngBegin(&png, data.data(), data.size())) return false;
    w = png.width;
    h = png.height;
    return true;
}

static bool ProbeWebp(const std::vector<BYTE>& data, long long& w, long long& h)
{
    const Codecs& c = GetCodecs();
    if (!c.webpInfo) return false;
    int width = 0, height = 0;
    if (!c.webpInfo(data.data(), data.size(), &width, &height)) return false;
    w = width;
    h = height;
    return true;
}

// Lets libavcodec decode frame 0 and reports its size.
static bool ProbeGif(const std::vector<BYTE>& data, long long& w, long long& h)
{
    const volatile bool stop = false;
    GifPlayer player;
    if (!player.Open(std::make_shared<std::vector<BYTE>>(data), stop)) return false;
    w = player.canvas.width;
    h = player.canvas.height;
    return true;
}

static bool ProbeJxl(const std::vector<BYTE>& data, long long& w, long long& h)
{
    const Codecs& c = GetCodecs();
    if (!c.jxlCreate || !c.jxlDestroy || !c.jxlSubscribe || !c.jxlSetInput ||
        !c.jxlCloseInput || !c.jxlProcess || !c.jxlGetInfo)
        return false;
    void* dec = c.jxlCreate(nullptr);
    if (!dec) return false;

    bool ok = false;
    if (c.jxlSubscribe(dec, 0x40) == 0 &&
        c.jxlSetInput(dec, data.data(), data.size()) == 0) {
        c.jxlCloseInput(dec);
        JxlInfo info = {};
        if (c.jxlProcess(dec) == 0x40 && c.jxlGetInfo(dec, &info) == 0) {
            w = info.xsize;
            h = info.ysize;
            ok = true;
        }
    }
    c.jxlDestroy(dec);
    return ok;
}

// Reads the image size from encoded data.
static bool ProbeData(const std::vector<BYTE>& data, SIZE& size)
{
    if (data.size() < 12) return false;

    const BYTE* d = data.data();
    long long w = 0, h = 0;
    bool ok = false;
    if (d[0] == 0xFF && d[1] == 0xD8)
        ok = ProbeJpeg(data, w, h);
    else if (memcmp(d, "\x89PNG", 4) == 0)
        ok = ProbePng(data, w, h);
    else if (memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0)
        ok = ProbeWebp(data, w, h);
    else if (memcmp(d, "GIF8", 4) == 0)
        ok = ProbeGif(data, w, h);
    else if ((d[0] == 0xFF && d[1] == 0x0A) || memcmp(d, "\0\0\0\x0CJXL ", 8) == 0)
        ok = ProbeJxl(data, w, h);

    if (!ok || w <= 0 || h <= 0 || w > 65535 || h > 65535) return false;
    size = { (LONG)w, (LONG)h };
    return true;
}

// Size of the first sorted image in an archive.
static bool ProbeDimensions(Archive& archive, SIZE& size)
{
    if (!archive.handler || archive.pages.empty()) return false;

    UINT32 index = archive.pages[0].index;
    ProbeExtractor* callback = new ProbeExtractor(index);
    HRESULT hr = archive.handler->Extract(&index, 1, 0, callback);
    std::vector<BYTE> data;
    if (hr == S_OK && callback->result == 0) data.swap(callback->out->data);
    callback->Release();
    return ProbeData(data, size);
}

// Size of a standalone image. Usually only the start of the file is needed.
static bool ProbeFile(const wchar_t* path, SIZE& size)
{
    std::vector<BYTE> data;
    long long total = ReadStart(path, data, kProbeBytes);
    if (total <= 0 || total > (long long)kMaxFileBytes) return false;
    if (ProbeData(data, size)) return true;

    // Large metadata blocks can push the dimensions past the first read.
    return total > (long long)data.size() &&
           ReadStart(path, data, kMaxFileBytes) > 0 && ProbeData(data, size);
}

// ================================================================ Background loading

struct Slot {
    std::shared_ptr<std::vector<BYTE>> bytes;
    std::shared_ptr<Picture> picture;
    bool busy = false, failed = false;
};

struct Session {
    Archive archive; // unused for a standalone image
    std::wstring single; // file name of a standalone image
    std::vector<Slot> slots;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    std::vector<HANDLE> threads;
    HWND hwnd = nullptr;
    size_t want = 0, stored = 0;
    int boxW = 1, boxH = 1;
    volatile bool stop = false;

    Session()
    {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&cv);
    }
    ~Session()
    {
        EnterCriticalSection(&cs);
        stop = true;
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
        for (HANDLE t : threads) {
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
        }
        DeleteCriticalSection(&cs);
    }

    // True for pages in the cache window: want - 1 .. want + 2.
    bool Near(size_t p) const
    {
        long long delta = (long long)p - (long long)want;
        return delta >= -1 && delta <= 2;
    }

    // First page of the window, most urgent first, that matches; slots.size() if none.
    template <class Pred>
    size_t FirstInWindow(Pred pred) const
    {
        for (int step : { 0, 1, 2, -1 }) {
            size_t p = want + (size_t)step; // before page 0 this wraps out of range
            if (p < slots.size() && pred(slots[p])) return p;
        }
        return slots.size();
    }

    const std::wstring& Name(size_t page) const
    {
        return archive.pages.empty() ? single : archive.pages[page].name;
    }

    void SetBox(SIZE box)
    {
        EnterCriticalSection(&cs);
        boxW = std::max(1, (int)box.cx);
        boxH = std::max(1, (int)box.cy);
        LeaveCriticalSection(&cs);
    }

    void Deliver(size_t page, std::vector<BYTE>& data, bool ok)
    {
        EnterCriticalSection(&cs);
        Slot& s = slots[page];
        if (!ok || data.empty()) {
            s.failed = true;
        } else if (!s.bytes && (stored + data.size() <= (kCacheMB << 20) || Near(page))) {
            stored += data.size();
            s.bytes = std::make_shared<std::vector<BYTE>>();
            s.bytes->swap(data);
        }
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
    }

    void Extract(size_t page);
    void ExtractLoop();
    void DecodeLoop();

    static DWORD WINAPI ExtractThread(void* p)
    {
        try { static_cast<Session*>(p)->ExtractLoop(); } catch (...) {}
        return 0;
    }
    static DWORD WINAPI DecodeThread(void* p)
    {
        static_cast<Session*>(p)->DecodeLoop();
        return 0;
    }

    bool Open(const wchar_t* path, HWND window, SIZE box)
    {
        const bool zip = IsZip(path);
        std::shared_ptr<std::vector<BYTE>> file;
        if (zip) {
            if (!archive.Open(path)) return false;
        } else {
            if (!IsSupportedImage(path)) return false;
            file = std::make_shared<std::vector<BYTE>>();
            long long total = ReadStart(path, *file, kMaxFileBytes);
            if (total <= 0 || total > (long long)kMaxFileBytes) return false;
            single = PathFindFileNameW(path);
        }

        GetCodecs();
        hwnd = window;
        SetBox(box);
        slots.resize(zip ? archive.pages.size() : 1);
        if (!zip) {
            stored = file->size();
            slots[0].bytes = file;
        }

        int decoders = 1;
        if (zip) {
            SYSTEM_INFO si;
            GetSystemInfo(&si);
            decoders = std::clamp((int)si.dwNumberOfProcessors - 1, 1, 3);
            threads.push_back(CreateThread(nullptr, 0, ExtractThread, this, 0, nullptr));
        }
        for (int i = 0; i < decoders; ++i)
            threads.push_back(CreateThread(nullptr, 0, DecodeThread, this, 0, nullptr));
        return true;
    }

    std::shared_ptr<Picture> Request(size_t page)
    {
        EnterCriticalSection(&cs);
        want = page;
        for (size_t i = 0; i < slots.size(); ++i)
            if (!Near(i)) slots[i].picture.reset();
        std::shared_ptr<Picture> result = slots[page].picture;
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
        return result;
    }

    std::shared_ptr<Picture> Wait(size_t page)
    {
        EnterCriticalSection(&cs);
        while (!slots[page].picture && !slots[page].failed)
            SleepConditionVariableCS(&cv, &cs, INFINITE);
        std::shared_ptr<Picture> result = slots[page].picture;
        LeaveCriticalSection(&cs);
        return result;
    }
};

struct Extractor : ComObject<IExtractCallback_> {
    Session* session;
    UINT32 target;
    size_t page;
    MemoryStream* out = nullptr;

    Extractor(Session* s, UINT32 index, size_t p) : session(s), target(index), page(p) {}
    ~Extractor() override { if (out) out->Release(); }
    bool Supports(REFIID iid) override
    {
        return iid == IID_ExtractCallback_ || iid == IID_Progress_;
    }
    STDMETHODIMP SetTotal(UINT64) override { return S_OK; }
    STDMETHODIMP SetCompleted(const UINT64*) override { return session->stop ? E_ABORT : S_OK; }
    STDMETHODIMP GetStream(UINT32 index, ISeqOutStream** stream, INT32 mode) override
    {
        *stream = nullptr;
        if (session->stop) return E_ABORT;
        if (mode == 0 && index == target && !out) {
            out = new MemoryStream;
            out->AddRef();
            *stream = out;
        }
        return S_OK;
    }
    STDMETHODIMP PrepareOperation(INT32) override { return S_OK; }
    STDMETHODIMP SetOperationResult(INT32 result) override
    {
        if (out) {
            session->Deliver(page, out->data, result == 0);
            out->Release();
            out = nullptr;
        }
        return S_OK;
    }
};

void Session::Extract(size_t page)
{
    UINT32 index = archive.pages[page].index;
    Extractor* callback = new Extractor(this, index, page);
    archive.handler->Extract(&index, 1, 0, callback);
    callback->Release();
}

void Session::ExtractLoop()
{
    for (;;) {
        size_t page;
        EnterCriticalSection(&cs);
        for (;;) {
            if (stop) {
                LeaveCriticalSection(&cs);
                return;
            }
            page = FirstInWindow([](const Slot& s) {
                return !s.bytes && !s.picture && !s.failed;
            });
            if (page < slots.size()) break;
            SleepConditionVariableCS(&cv, &cs, INFINITE);
        }
        LeaveCriticalSection(&cs);

        Extract(page);

        EnterCriticalSection(&cs);
        if (!stop && !slots[page].bytes && Near(page)) slots[page].failed = true;
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
    }
}

void Session::DecodeLoop()
{
    EnterCriticalSection(&cs);
    while (!stop) {
        size_t page = FirstInWindow([](const Slot& s) {
            return s.bytes && !s.picture && !s.busy && !s.failed;
        });
        if (page == slots.size()) {
            SleepConditionVariableCS(&cv, &cs, INFINITE);
            continue;
        }
        slots[page].busy = true;
        std::shared_ptr<std::vector<BYTE>> bytes = slots[page].bytes;
        int w = boxW, h = boxH;
        LeaveCriticalSection(&cs);

        std::shared_ptr<Picture> picture;
        try {
            picture = std::make_shared<Picture>();
            if (Decode(bytes, *picture, stop))
                Shrink(*picture, w, h, stop);
            else
                picture.reset();
        } catch (...) {
            picture.reset();
        }

        EnterCriticalSection(&cs);
        slots[page].busy = false;
        if (!picture) slots[page].failed = true;
        else if (Near(page)) slots[page].picture = picture;
        if (stored > (kCacheMB << 20) && slots[page].bytes) {
            stored -= slots[page].bytes->size();
            slots[page].bytes.reset();
        }
        if (page == want) PostMessageW(hwnd, kPageReady, page, 0);
        WakeAllConditionVariable(&cv);
    }
    LeaveCriticalSection(&cs);
}

// ================================================================ Viewer

struct Viewer {
    std::unique_ptr<Session> session;
    std::shared_ptr<Picture> shown;
    size_t page = 0;
    std::wstring message;
    int wheel = 0;
    bool counter = false;
    POINT last = {};
    HHOOK keys = nullptr; // keyboard interception
    HWINEVENTHOOK foreground = nullptr; // [TOPMOST] foreground window changes

    size_t frame = 0; // current animation frame
    uint32_t played = 0; // completed animation loops
    ULONGLONG due = 0; // when the current frame should end

    RECT view = {}; // the fitted image, client coordinates
    bool zooming = false; // true while the button is held
    HWND zoom = nullptr; // fullscreen overlay, only while zooming
    int panX = 0, panY = 0; // zoomed image offset on the screen (never > 0)
};

// The pixels on display right now. Requires v->shown.
static const Image& Current(const Viewer* v)
{
    const Picture& pic = *v->shown;
    if (v->frame == 0) return pic.full;
    if (pic.gif) return pic.gif->canvas;
    return v->frame > pic.rest.size() ? pic.full : pic.rest[v->frame - 1];
}

static MONITORINFO Monitor(HWND hwnd)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    return mi;
}

// The area pages are pre-scaled for: the client area, or the monitor if still empty.
static SIZE Box(HWND hwnd)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (IsRectEmpty(&rc)) rc = Monitor(hwnd).rcMonitor;
    return { Width(rc), Height(rc) };
}

// ================================================================ Always on top [TOPMOST]

// The standalone viewer frame, or nullptr (for example in a Lister preview pane).
static HWND HostFrame(HWND hwnd)
{
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (!root) return nullptr;
    wchar_t cls[64] = {};
    GetClassNameW(root, cls, 64);
    return lstrcmpiW(cls, kHostClass) == 0 ? root : nullptr;
}

static void RaiseFrame(HWND root)
{
    if (!root || !IsWindow(root) || IsIconic(root)) return;
    // A disabled frame has a modal dialog open; do not cover it.
    if (!IsWindowEnabled(root)) return;

    // Do not push the frame over an open menu.
    GUITHREADINFO gui = {};
    gui.cbSize = sizeof(gui);
    if (GetGUIThreadInfo(GetWindowThreadProcessId(root, nullptr), &gui) &&
        (gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)))
        return;

    SetWindowPos(root, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

// Raises the frame, then puts the zoom overlay (if any) above it.
static void KeepOnTop(HWND hwnd, HWND zoom)
{
    HWND root = HostFrame(hwnd);
    if (!root) return;
    RaiseFrame(root);
    if (zoom && IsWindow(zoom))
        SetWindowPos(zoom, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static BOOL CALLBACK RaiseThreadViewer(HWND top, LPARAM)
{
    HWND viewer = FindWindowExW(top, nullptr, kClass, nullptr);
    if (viewer) {
        Viewer* v = reinterpret_cast<Viewer*>(GetWindowLongPtrW(viewer, GWLP_USERDATA));
        if (v) KeepOnTop(viewer, v->zoom);
    }
    return TRUE;
}

// Runs on the viewer's own thread whenever any program changes the foreground window.
static void CALLBACK ForegroundHook(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
{
    EnumThreadWindows(GetCurrentThreadId(), RaiseThreadViewer, 0);
}

// ================================================================ Drawing

// Centers the image in the client area, shrinking it if needed but never enlarging.
static RECT FitRect(const RECT& client, const Image& img)
{
    SIZE s = Scaled(img, std::min(1.0, FitScale(img, client.right, client.bottom)));
    LONG x = (client.right - s.cx) / 2, y = (client.bottom - s.cy) / 2;
    return { x, y, x + s.cx, y + s.cy };
}

// Recalculates the fitted image box for the current image and client size.
static void LockView(HWND hwnd, Viewer* v)
{
    SetRectEmpty(&v->view);
    if (!v->shown) return;
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (!IsRectEmpty(&rc)) v->view = FitRect(rc, v->shown->full);
}

static BITMAPINFO DibInfo(int width, int height)
{
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    return bi;
}

// 'fast' trades scaling quality for speed during GIF playback.
static void Draw(HDC dc, const Image& img, const RECT& dst, bool fast)
{
    BITMAPINFO bi = DibInfo(img.width, img.height);
    int w = Width(dst), h = Height(dst);
    bool exact = w == img.width && h == img.height;
    SetStretchBltMode(dc, exact || fast ? COLORONCOLOR : HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, dst.left, dst.top, w, h, 0, 0, img.width, img.height,
                  img.pixels.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
}

typedef BOOL(WINAPI* AlphaBlendFn)(HDC, int, int, int, int, HDC, int, int, int, int,
                                   BLENDFUNCTION);

// Loaded at run time, so msimg32 is not needed on the linker command line.
static AlphaBlendFn LoadAlphaBlend()
{
    AlphaBlendFn fn;
    Bind(LoadLibraryExW(L"msimg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
         fn, "AlphaBlend");
    return fn;
}

// Darkens an area with 50% transparent black.
static void ShadeRect(HDC dc, const RECT& box)
{
    static AlphaBlendFn blend = LoadAlphaBlend();
    bool done = false;

    if (blend) {
        HDC source = CreateCompatibleDC(dc);
        BITMAPINFO bi = DibInfo(1, 1);
        void* bits = nullptr;
        HBITMAP pixel = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (source && pixel && bits) {
            *static_cast<DWORD*>(bits) = 0; // black
            HGDIOBJ old = SelectObject(source, pixel);
            BLENDFUNCTION mode = { AC_SRC_OVER, 0, 128, 0 };
            done = blend(dc, box.left, box.top, Width(box), Height(box),
                         source, 0, 0, 1, 1, mode) != FALSE;
            SelectObject(source, old);
        }
        if (pixel) DeleteObject(pixel);
        if (source) DeleteDC(source);
    }
    // Fallback keeps the text readable if blending is unavailable.
    if (!done) FillRect(dc, &box, (HBRUSH)GetStockObject(BLACK_BRUSH));
}

// Bottom of the part of the window that is really visible, in client coordinates.
// This asks the window's own DC: the paint buffer knows nothing about clipping.
static LONG VisibleBottom(HWND hwnd, const RECT& client)
{
    LONG bottom = client.bottom;

    HDC window = GetDC(hwnd);
    if (window) {
        RECT clip = {};
        int region = GetClipBox(window, &clip);
        if (region == SIMPLEREGION || region == COMPLEXREGION)
            bottom = std::min(bottom, clip.bottom);
        ReleaseDC(hwnd, window);
    }

    // The window may also hang below the edge of the monitor.
    RECT screen = Monitor(hwnd).rcMonitor;
    MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&screen), 2);
    bottom = std::min(bottom, screen.bottom);

    return bottom > client.top ? bottom : client.bottom;
}

// Shows error messages for any file, and the page number for ZIP archives only.
static void DrawCounter(HDC dc, const RECT& rc, Viewer* v)
{
    std::wstring text = v->message;
    if (text.empty() && v->counter && v->session && !v->session->archive.pages.empty())
        text = std::to_wstring(v->page + 1) + L" / " +
               std::to_wstring(v->session->slots.size());
    if (text.empty()) return;

    NONCLIENTMETRICSW metrics = {};
    metrics.cbSize = sizeof(metrics);
    HFONT font = nullptr;
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
        font = CreateFontIndirectW(&metrics.lfMessageFont);
    HGDIOBJ old = SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));

    // Padding follows the active font, so it scales with DPI and system text size.
    TEXTMETRICW tm = {};
    GetTextMetricsW(dc, &tm);
    int padX = std::max(1L, tm.tmAveCharWidth);
    int padY = std::max<long>(2, tm.tmDescent);

    RECT measured = {};
    DrawTextW(dc, text.c_str(), -1, &measured, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);

    // Centered, flush with the visible bottom edge, and never larger than that area.
    int w = std::min(Width(measured) + padX * 2, Width(rc));
    int h = std::min(Height(measured) + padY * 2, Height(rc));
    RECT box;
    box.left = rc.left + (Width(rc) - w) / 2;
    box.right = box.left + w;
    box.bottom = rc.bottom;
    box.top = box.bottom - h;

    ShadeRect(dc, box);

    RECT inner = box;
    if (w > padX * 2) InflateRect(&inner, -padX, 0);
    int oldMode = SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    DrawTextW(dc, text.c_str(), -1, &inner,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SetBkMode(dc, oldMode);

    SelectObject(dc, old);
    if (font) DeleteObject(font);
}

static void Paint(HWND hwnd, Viewer* v)
{
    PAINTSTRUCT ps;
    HDC screen = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (!IsRectEmpty(&rc)) {
        HDC dc = CreateCompatibleDC(screen);
        HBITMAP buffer = CreateCompatibleBitmap(screen, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(dc, buffer);
        FillRect(dc, &rc, GetSysColorBrush(kBackColor));

        if (v->shown && !IsRectEmpty(&v->view)) {
            const Image& fit = v->shown->fit;
            // The pre-scaled copy holds frame 0 only, so animations skip it.
            bool useFit = !v->shown->Animated() && !fit.pixels.empty() &&
                          fit.width >= Width(v->view);
            Draw(dc, useFit ? fit : Current(v), v->view, v->shown->gif != nullptr);
        }
        RECT area = rc;
        area.bottom = VisibleBottom(hwnd, rc);
        DrawCounter(dc, area, v);

        BitBlt(screen, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, old);
        DeleteObject(buffer);
        DeleteDC(dc);
    }
    EndPaint(hwnd, &ps);
}

// ================================================================ Fullscreen zoom

// The image covers the whole overlay, so no background fill is needed.
// Scales straight from the decoded pixels; COLORONCOLOR keeps panning fast.
static void PaintZoom(HWND zoom, Viewer* v)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(zoom, &ps);
    RECT screen;
    GetClientRect(zoom, &screen);
    if (v && v->shown && !IsRectEmpty(&screen)) {
        const Image& img = Current(v);
        SIZE s = Scaled(img, CoverScale(img, Width(screen), Height(screen)));
        RECT dst = { v->panX, v->panY, v->panX + s.cx, v->panY + s.cy };
        BITMAPINFO bi = DibInfo(img.width, img.height);
        SetStretchBltMode(dc, COLORONCOLOR);
        StretchDIBits(dc, dst.left, dst.top, Width(dst), Height(dst),
                      0, 0, img.width, img.height,
                      img.pixels.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
    }
    EndPaint(zoom, &ps);
}

// Maps the cursor position on the screen to the zoomed image offset.
// force repaints even if the offset is unchanged (new zoom or new page).
static void UpdateZoom(Viewer* v, bool force = false)
{
    if (!v->zooming || !v->zoom || !v->shown) return;
    RECT screen;
    GetWindowRect(v->zoom, &screen); // the monitor rectangle it was created with
    if (IsRectEmpty(&screen)) return;

    const Image& img = v->shown->full;
    SIZE s = Scaled(img, CoverScale(img, Width(screen), Height(screen)));

    POINT p;
    GetCursorPos(&p);
    double tx = std::clamp((double)(p.x - screen.left) / std::max(1, Width(screen) - 1),
                           0.0, 1.0);
    double ty = std::clamp((double)(p.y - screen.top) / std::max(1, Height(screen) - 1),
                           0.0, 1.0);
    int px = -(int)(tx * std::max(0L, s.cx - Width(screen)) + 0.5);
    int py = -(int)(ty * std::max(0L, s.cy - Height(screen)) + 0.5);

    if (force || px != v->panX || py != v->panY) {
        v->panX = px;
        v->panY = py;
        InvalidateRect(v->zoom, nullptr, FALSE);
        UpdateWindow(v->zoom);
    }
}

static LRESULT CALLBACK ZoomProc(HWND zoom, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) {
        // Remember which viewer this overlay belongs to.
        CREATESTRUCTW* create = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(zoom, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return DefWindowProcW(zoom, msg, wp, lp);
    }

    HWND viewer = reinterpret_cast<HWND>(GetWindowLongPtrW(zoom, GWLP_USERDATA));
    Viewer* v = viewer
        ? reinterpret_cast<Viewer*>(GetWindowLongPtrW(viewer, GWLP_USERDATA)) : nullptr;

    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_MOUSEWHEEL:
        if (viewer) return SendMessageW(viewer, msg, wp, lp);
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        PaintZoom(zoom, v);
        return 0;

    case WM_NCDESTROY:
        // Also covers Windows destroying the overlay along with its owner.
        if (v && v->zoom == zoom) v->zoom = nullptr;
        break;
    }
    return DefWindowProcW(zoom, msg, wp, lp);
}

static void EndZoom(HWND hwnd, Viewer* v)
{
    // Cleared first: ReleaseCapture sends WM_CAPTURECHANGED straight back to us.
    v->zooming = false;
    v->panX = v->panY = 0;
    HWND zoom = v->zoom;
    v->zoom = nullptr;
    if (zoom) DestroyWindow(zoom);
    if (GetCapture() == hwnd) ReleaseCapture();
    KeepOnTop(hwnd, nullptr); // [TOPMOST]
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void BeginZoom(HWND hwnd, Viewer* v)
{
    if (v->zooming || !v->shown) return;

    POINT p;
    GetCursorPos(&p);
    ScreenToClient(hwnd, &p);
    if (!PtInRect(&v->view, p)) return; // click was beside the image

    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (GetForegroundWindow() != root) SetForegroundWindow(root);
    KeepOnTop(hwnd, nullptr); // [TOPMOST]

    RECT screen = Monitor(hwnd).rcMonitor;
    v->zoom = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                              kZoomClass, L"", WS_POPUP,
                              screen.left, screen.top, Width(screen), Height(screen),
                              root, nullptr, g_module, hwnd);
    if (!v->zoom) return;

    v->zooming = true;
    SetCapture(hwnd);
    ShowWindow(v->zoom, SW_SHOWNOACTIVATE);
    KeepOnTop(hwnd, v->zoom); // [TOPMOST]
    UpdateZoom(v, true);
}

// ================================================================ Animation

// Schedules against a running deadline, so decode time does not slow playback.
static void ScheduleFrame(HWND hwnd, Viewer* v, UINT delay)
{
    ULONGLONG now = GetTickCount64();
    v->due += delay;
    if (v->due + 500 < now) v->due = now; // do not race to catch up after a stall
    SetTimer(hwnd, kAnimTimer, v->due > now ? (UINT)(v->due - now) : 0, nullptr);
}

static void StartAnimation(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    v->frame = 0;
    v->played = 0;
    if (!v->shown || !v->shown->Animated() || !v->session) return;

    // A cached GIF may have been played before, so rewind its decoder.
    GifPlayer* gif = v->shown->gif.get();
    if (gif && gif->next != 1) {
        gif->next = 0;
        if (!gif->Step(v->session->stop)) return;
    }
    v->due = GetTickCount64();
    ScheduleFrame(hwnd, v, v->shown->Delay(0));
}

static void NextFrame(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    if (!v->shown || !v->shown->Animated() || !v->session) return;

    Picture& pic = *v->shown;
    size_t next = v->frame + 1;
    if (next >= pic.FrameCount()) {
        if (pic.loops && ++v->played >= pic.loops) return; // stay on the last frame
        next = 0;
    }
    if (pic.gif) {
        if (next == 0) pic.gif->next = 0;
        if (!pic.gif->Step(v->session->stop)) return;
    }
    v->frame = next;
    ScheduleFrame(hwnd, v, pic.Delay(next));
    InvalidateRect(hwnd, nullptr, FALSE);
    if (v->zoom) {
        InvalidateRect(v->zoom, nullptr, FALSE);
        UpdateWindow(v->zoom);
    }
}

// ================================================================ Pages

// Shows the counter, or keeps it up. Repaints only when it was hidden.
static void ShowCounter(HWND hwnd, Viewer* v)
{
    SetTimer(hwnd, kCounterTimer, kCounterMs, nullptr);
    if (!v->counter) {
        v->counter = true;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

// Tells Opus the image size changed, so it can resize the viewer window.
static void NotifySize(HWND hwnd, Viewer* v)
{
    if (!v->shown) return;
    DVPNMSIZECHANGE nm = {};
    nm.hdr.hwndFrom = hwnd;
    nm.hdr.idFrom = static_cast<UINT_PTR>(GetDlgCtrlID(hwnd));
    nm.hdr.code = static_cast<UINT>(DVPN_SIZECHANGE);
    nm.szSize = { v->shown->full.width, v->shown->full.height };
    SendMessageW(GetParent(hwnd), WM_NOTIFY, nm.hdr.idFrom, reinterpret_cast<LPARAM>(&nm));
}

static void Display(HWND hwnd, Viewer* v, std::shared_ptr<Picture> picture)
{
    // Drop everything that belonged to the previous image before switching.
    SetRectEmpty(&v->view);
    v->panX = v->panY = 0;

    v->shown = picture;
    v->message.clear();
    StartAnimation(hwnd, v);
    LockView(hwnd, v);
    NotifySize(hwnd, v); // before painting; a resize arrives as WM_SIZE
    KeepOnTop(hwnd, v->zoom); // [TOPMOST]
    UpdateZoom(v, true);
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
}

static void GoTo(HWND hwnd, Viewer* v, long long page)
{
    if (!v->session) return;
    page = std::clamp(page, 0LL, (long long)v->session->slots.size() - 1);
    if (page == (long long)v->page) return;
    v->page = (size_t)page;
    v->message.clear();
    std::shared_ptr<Picture> picture = v->session->Request(v->page);
    if (picture) {
        Display(hwnd, v, picture);
    } else {
        InvalidateRect(hwnd, nullptr, FALSE); // new page number while it loads
        PostMessageW(hwnd, kPageReady, v->page, 0);
    }
}

// Moves by pages. Stepping past either end asks Opus for the neighbouring file.
static void StepPage(HWND hwnd, Viewer* v, long long step)
{
    if (!v->session || step == 0) return;

    if (step < 0 ? v->page == 0 : v->page + 1 >= v->session->slots.size()) {
        v->wheel = 0;
        PostMessageW(hwnd, kTurnFile,
                     step < 0 ? DVIEWERACTION_PREV : DVIEWERACTION_NEXT, 0);
        return;
    }
    GoTo(hwnd, v, (long long)v->page + step);
    ShowCounter(hwnd, v);
}

// Returns false only when nothing is open, so Opus can handle the wheel.
static bool HandleWheel(HWND hwnd, Viewer* v, WPARAM wp)
{
    if (!v->session) return false;
    v->wheel += GET_WHEEL_DELTA_WPARAM(wp);
    int notches = v->wheel / WHEEL_DELTA;
    v->wheel %= WHEEL_DELTA;
    if (notches) StepPage(hwnd, v, -notches);
    return true;
}

// False leaves the key (Space included) to Opus / QuickShow.
static bool HandleKey(HWND hwnd, Viewer* v, WPARAM key)
{
    if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0 || !v->session) return false;

    switch (key) {
    case VK_ESCAPE:
        if (!v->zooming) return false; // let Opus close the viewer as usual
        EndZoom(hwnd, v);
        return true;
    case VK_LEFT: case VK_UP: case VK_PRIOR: case VK_BACK:
        StepPage(hwnd, v, -1);
        return true;
    case VK_RIGHT: case VK_DOWN: case VK_NEXT:
        StepPage(hwnd, v, 1);
        return true;
    case VK_HOME: case VK_END: {
        // Jumps stay inside the current archive.
        long long target = key == VK_HOME ? 0 : (long long)v->session->slots.size() - 1;
        if (target == (long long)v->page) return v->zooming;
        GoTo(hwnd, v, target);
        ShowCounter(hwnd, v);
        return true;
    }
    default:
        return false;
    }
}

// ================================================================ Keyboard hook

// Finds the plugin viewer that a key message belongs to.
static HWND ViewerFor(HWND target)
{
    if (!target) return nullptr;
    wchar_t cls[64] = {};
    GetClassNameW(target, cls, 64);
    if (lstrcmpW(cls, kClass) == 0) return target;
    if (lstrcmpW(cls, kZoomClass) == 0)
        return reinterpret_cast<HWND>(GetWindowLongPtrW(target, GWLP_USERDATA));
    if (lstrcmpiW(cls, L"Edit") == 0) return nullptr;

    HWND root = HostFrame(target); // [TOPMOST] same class check as before, now shared
    if (!root) return nullptr;
    return FindWindowExW(root, nullptr, kClass, nullptr);
}

// Sees key presses before Opus turns them into its own shortcuts.
static LRESULT CALLBACK KeyHook(int code, WPARAM wp, LPARAM lp)
{
    MSG* m = reinterpret_cast<MSG*>(lp);
    if (code == HC_ACTION && wp == PM_REMOVE && m->message == WM_KEYDOWN) {
        HWND viewer = ViewerFor(m->hwnd);
        Viewer* v = viewer
            ? reinterpret_cast<Viewer*>(GetWindowLongPtrW(viewer, GWLP_USERDATA)) : nullptr;
        if (v) {
            ShowCounter(viewer, v);
            if (m->wParam != VK_SPACE && HandleKey(viewer, v, m->wParam))
                m->message = WM_NULL; // consumed
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// ================================================================ Loading

static void Clear(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kCounterTimer);
    KillTimer(hwnd, kAnimTimer);
    EndZoom(hwnd, v);
    v->session.reset();
    v->shown.reset();
    SetRectEmpty(&v->view);
    v->page = 0;
    v->frame = 0;
    v->played = 0;
    v->wheel = 0;
    v->counter = false;
    v->message.clear();
}

static BOOL Load(HWND hwnd, Viewer* v, const wchar_t* path)
{
    Clear(hwnd, v);
    if (!path) return FALSE;
    try {
        v->session.reset(new Session);
        if (!v->session->Open(path, hwnd, Box(hwnd))) {
            v->session.reset();
            return FALSE;
        }
    } catch (...) {
        v->session.reset();
        return FALSE;
    }
    std::shared_ptr<Picture> first = v->session->Wait(0);
    if (!first) {
        Clear(hwnd, v);
        return FALSE;
    }
    Display(hwnd, v, first);
    return TRUE;
}

// ================================================================ Viewer window

static LRESULT CALLBACK ViewerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Viewer* v = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(new Viewer));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!v) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_CREATE:
        GetCursorPos(&v->last);
        v->keys = SetWindowsHookExW(WH_GETMESSAGE, KeyHook, nullptr, GetCurrentThreadId());
        if (HostFrame(hwnd)) { // [TOPMOST] standalone viewer only
            v->foreground = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                            nullptr, ForegroundHook, 0, 0,
                                            WINEVENT_OUTOFCONTEXT);
            SetTimer(hwnd, kTopTimer, kTopMs, nullptr);
            KeepOnTop(hwnd, nullptr);
        }
        return 0;

    case DVPLUGINMSG_LOADW: {
        BOOL loaded = Load(hwnd, v, reinterpret_cast<const wchar_t*>(lp));
        KeepOnTop(hwnd, v->zoom); // [TOPMOST]
        return loaded;
    }

    case kTurnFile: {
        // Opus may load another file or destroy this window during the call,
        // so v must not be used afterwards.
        HWND root = HostFrame(hwnd); // [TOPMOST] remember it before the call
        KeepOnTop(hwnd, v->zoom);
        NMHDR nmh = { hwnd, static_cast<UINT_PTR>(wp), static_cast<UINT>(DVPN_BUTTONACTION) };
        SendMessageW(GetParent(hwnd), WM_NOTIFY, nmh.idFrom,
                     reinterpret_cast<LPARAM>(&nmh));
        RaiseFrame(root); // [TOPMOST] safe even if hwnd is gone
        return 0;
    }

    case kPageReady: {
        if (!v->session || wp != v->page) return 0;
        Session* s = v->session.get();
        EnterCriticalSection(&s->cs);
        std::shared_ptr<Picture> picture = s->slots[v->page].picture;
        bool failed = s->slots[v->page].failed;
        LeaveCriticalSection(&s->cs);
        if (picture && picture != v->shown) {
            Display(hwnd, v, picture);
        } else if (failed) {
            KillTimer(hwnd, kAnimTimer);
            v->shown.reset();
            v->frame = 0;
            SetRectEmpty(&v->view);
            v->message = L"Cannot display " + s->Name(v->page);
            EndZoom(hwnd, v);
        }
        return 0;
    }

    case DVPLUGINMSG_GETIMAGEINFOW: {
        VIEWERPLUGINFILEINFOW* info = reinterpret_cast<VIEWERPLUGINFILEINFOW*>(lp);
        if (!info || !v->shown) return FALSE;
        info->dwFlags |= DVPFIF_CanReturnViewer;
        info->wMajorType = DVPMajorType_Image;
        info->wMinorType = 0;
        info->szImageSize = { v->shown->full.width, v->shown->full.height };
        info->iNumBits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETPICSIZE:
    case DVPLUGINMSG_GETORIGINALPICSIZE:
    case DVPLUGINMSG_GETEFFECTIVEPICSIZE: {
        if (!v->shown) return FALSE;
        SIZE* size = reinterpret_cast<SIZE*>(lp);
        int* bits = reinterpret_cast<int*>(wp);
        if (size) *size = { v->shown->full.width, v->shown->full.height };
        if (bits) *bits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETCAPABILITIES:
        return VPCAPABILITY_WANTFOCUS | VPCAPABILITY_WANTMOUSEWHEEL |
               VPCAPABILITY_HASACCELERATORS;

    case DVPLUGINMSG_TRANSLATEACCEL: {
        MSG* m = reinterpret_cast<MSG*>(lp);
        if (!m || m->message != WM_KEYDOWN) return FALSE;
        ShowCounter(hwnd, v);
        return HandleKey(hwnd, v, m->wParam);
    }

    case DVPLUGINMSG_CLEAR:
    case DVPLUGINMSG_CLEARFORDELETE:
        Clear(hwnd, v);
        InvalidateRect(hwnd, nullptr, FALSE);
        return TRUE;

    case DVPLUGINMSG_MOUSEWHEEL:
        return HandleWheel(hwnd, v, wp) ? TRUE : FALSE;

    case WM_MOUSEWHEEL:
        if (HandleWheel(hwnd, v, wp)) return 0;
        break;

    case WM_LBUTTONDOWN:
        SetFocus(hwnd);
        GetCursorPos(&v->last);
        BeginZoom(hwnd, v);
        return 0;

    case WM_LBUTTONUP:
        EndZoom(hwnd, v);
        UpdateWindow(hwnd);
        return 0;

    case WM_CAPTURECHANGED:
        if (v->zooming) EndZoom(hwnd, v);
        return 0;

    case WM_MOUSEMOVE: {
        POINT now;
        GetCursorPos(&now);
        if (now.x == v->last.x && now.y == v->last.y) return 0;
        v->last = now;
        if (v->zooming) UpdateZoom(v);
        else ShowCounter(hwnd, v);
        return 0;
    }

    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;

    case WM_KEYDOWN:
        ShowCounter(hwnd, v);
        if (HandleKey(hwnd, v, wp)) return 0;
        break;

    case WM_SHOWWINDOW: // [TOPMOST]
        if (wp) KeepOnTop(hwnd, v->zoom);
        break;

    case WM_TIMER:
        if (wp == kCounterTimer) {
            KillTimer(hwnd, kCounterTimer);
            v->counter = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == kAnimTimer) {
            NextFrame(hwnd, v);
        } else if (wp == kTopTimer) { // [TOPMOST]
            KeepOnTop(hwnd, v->zoom);
        }
        return 0;

    case DVPLUGINMSG_RESIZE:
    case DVPLUGINMSG_REDRAW:
    case WM_SIZE:
        if (v->session) v->session->SetBox(Box(hwnd)); // pre-scale later pages
        LockView(hwnd, v);
        KeepOnTop(hwnd, v->zoom); // [TOPMOST]
        UpdateZoom(v);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        Paint(hwnd, v);
        return 0;

    case WM_DESTROY:
        if (v->keys) UnhookWindowsHookEx(v->keys);
        v->keys = nullptr;
        if (v->foreground) UnhookWinEvent(v->foreground); // [TOPMOST]
        v->foreground = nullptr;
        KillTimer(hwnd, kTopTimer);
        Clear(hwnd, v);
        return 0;

    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete v;
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ================================================================ Plugin exports

static void Copy(LPWSTR dst, UINT cch, const wchar_t* src)
{
    if (dst && cch) lstrcpynW(dst, src, cch);
}

PLUGIN_EXPORT BOOL DVP_IdentifyW(LPVIEWERPLUGININFOW info)
{
    if (!info) return FALSE;
    info->dwFlags = DVPFIF_ExtensionsOnly | DVPFIF_NoThumbnails |
                    DVPFIF_OverrideInternal | DVPFIF_NoFileInformation;
    info->dwVersionHigh = MAKELONG(0, 1);
    info->dwVersionLow = 0;
    Copy(info->lpszHandleExts, info->cchHandleExtsMax,
         L".zip;.jpg;.jpeg;.jpe;.jfif;.png;.webp;.jxl;.gif");
    Copy(info->lpszName, info->cchNameMax, L"Image Viewer");
    info->uiMajorFileType = DVPMajorType_Image;
    info->idPlugin = kPluginGuid;
    return TRUE;
}

PLUGIN_EXPORT BOOL DVP_IdentifyFileW(HWND, LPWSTR name, LPVIEWERPLUGINFILEINFOW info, HANDLE)
{
    if (!name || !info) return FALSE;
    SIZE size = {};
    try {
        if (IsZip(name)) {
            Archive archive;
            if (!archive.Open(name)) return FALSE;
            if (!ProbeDimensions(archive, size)) size = {};
        } else if (!IsSupportedImage(name) || !ProbeFile(name, size)) {
            return FALSE; // Opus can still try its own viewer
        }
    } catch (...) {
        return FALSE;
    }
    info->dwFlags |= DVPFIF_CanReturnViewer;
    info->wMajorType = DVPMajorType_Image;
    info->wMinorType = 0;
    info->szImageSize = size;
    info->iNumBits = size.cx ? 24 : 0;
    return TRUE;
}

PLUGIN_EXPORT HWND DVP_CreateViewer(HWND parent, LPRECT rc, DWORD flags)
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = ViewerProc;
    wc.hInstance = g_module;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);

    wc.lpfnWndProc = ZoomProc;
    wc.lpszClassName = kZoomClass;
    RegisterClassW(&wc);

    DWORD exStyle = (flags & DVPCVF_Border) ? WS_EX_CLIENTEDGE : 0;
    return CreateWindowExW(exStyle, kClass, L"", WS_CHILD | WS_VISIBLE,
                           rc->left, rc->top, Width(*rc), Height(*rc),
                           parent, nullptr, g_module, nullptr);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
    } else if (reason == DLL_PROCESS_DETACH && !reserved) {
        UnregisterClassW(kClass, instance);
        UnregisterClassW(kZoomClass, instance);
    }
    return TRUE;
}
