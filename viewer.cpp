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
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#define VIEWER_SSE2 1
#endif

extern "C" {
#include "viewer plugins.h"
}

// Exports a function from the DLL (replaces the .def file; build with -Wl,--kill-at).
#define PLUGIN_EXPORT extern "C" __declspec(dllexport)

// ================================================================ Settings

static const UINT kCounterMs = 100; // page index and layers panel hide after this idle time
static const DWORD kTurnTimeoutMs = 1000; // longest wait for Opus to load the next file
static const size_t kCacheMB = 512; // memory for extracted pages
static const size_t kMaxFileBytes = 256u * 1024 * 1024; // largest single image file
static const size_t kMaxPsdBytes = 1024u * 1024 * 1024; // largest PSD / PSB file
static const size_t kMaxPdfBytes = 1024u * 1024 * 1024; // largest PDF inside a ZIP
static const size_t kPrefetchDocBytes = 64u * 1024 * 1024; // larger PDF / PSD entries wait
static const size_t kProbePdfBytes = 64u * 1024 * 1024; // largest PDF extracted to identify
static const size_t kPsdCacheBytes = 768u * 1024 * 1024; // memory for decoded PSD layers
static const size_t kProbeBytes = 64u * 1024; // first read when probing a file
static const long long kMaxPixels = 100000000LL; // largest decoded image
static const long long kMaxZoomPixels = 32000000LL; // largest rendered PDF page
static const size_t kKeepFiles = 6; // standalone images kept ready per viewer
static const int kBackColor = COLOR_BTNFACE; // fills any space around an image
static const long long kLastPage = LLONG_MAX; // clamped to the last page

static HINSTANCE g_module;
static const wchar_t kClass[] = L"DOpusImageViewer";
static const wchar_t kZoomClass[] = L"DOpusImageViewerZoom";
static const UINT kStep = WM_APP + 1; // wParam = jump to an end, lParam = direction
static const UINT kPrefetch = WM_APP + 2;
static const UINT kLayersReady = WM_APP + 3; // a PSD has been composited again
static const UINT_PTR kCounterTimer = 1;
static const UINT_PTR kAnimTimer = 2;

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

static bool IsPdf(const wchar_t* path)
{
    return lstrcmpiW(PathFindExtensionW(path), L".pdf") == 0;
}

static bool IsPsd(const wchar_t* path)
{
    const wchar_t* ext = PathFindExtensionW(path);
    return lstrcmpiW(ext, L".psd") == 0 || lstrcmpiW(ext, L".psb") == 0;
}

// Files with pages or layers. They are opened afresh each time and not preloaded.
static bool IsDocument(const wchar_t* path)
{
    return IsZip(path) || IsPdf(path) || IsPsd(path);
}

// Still and animated image formats the plugin can decode.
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

struct Stamp {
    ULONGLONG time = 0, size = 0;
};

static Stamp FileStamp(const wchar_t* path)
{
    Stamp s;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &a)) {
        s.time = ((ULONGLONG)a.ftLastWriteTime.dwHighDateTime << 32) |
                 a.ftLastWriteTime.dwLowDateTime;
        s.size = ((ULONGLONG)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    }
    return s;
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

// Must match wuffs_anim_frame_info in wuffs.dll.
struct WuffsFrame {
    uint32_t index;
    uint32_t duration_ms;
    uint32_t left, top, right, bottom;
};

typedef int (__stdcall* WuffsInfoFn)(const uint8_t*, size_t, uint32_t*, uint32_t*,
                                     int*, uint32_t*, uint32_t*);
typedef uint8_t* (__stdcall* WuffsDecodeFn)(const uint8_t*, size_t,
                                            uint32_t*, uint32_t*, size_t*);
typedef void* (__stdcall* WuffsOpenFn)(const uint8_t*, size_t);

struct Codecs {
    void* (*tjInit)();
    int (*tjHeader)(void*, const unsigned char*, unsigned long, int*, int*, int*, int*);
    int (*tjDecode)(void*, const unsigned char*, unsigned long, unsigned char*,
                    int, int, int, int, int);
    int (*tjErrorCode)(void*);
    int (*tjDestroy)(void*);
    // wuffs.dll: PNG, GIF and WebP
    int (__stdcall* pngInfo)(const uint8_t*, size_t, uint32_t*, uint32_t*);
    WuffsDecodeFn pngDecode, gifDecode, webpDecode;
    WuffsInfoFn gifInfo, webpInfo;
    void (__stdcall* wuffsFree)(void*);
    WuffsOpenFn gifOpen, webpOpen;
    int (__stdcall* animNext)(void*, uint8_t*, size_t, size_t, WuffsFrame*);
    int (__stdcall* animRewind)(void*);
    void (__stdcall* animClose)(void*);
    // JPEG XL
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

    Codecs()
    {
        HMODULE jpeg = LoadAnyLocal({ L"libturbojpeg.dll", L"libjpeg-8.dll" },
                                    "tjInitDecompress");
        Bind(jpeg, tjInit, "tjInitDecompress");
        Bind(jpeg, tjHeader, "tjDecompressHeader3");
        Bind(jpeg, tjDecode, "tjDecompress2");
        Bind(jpeg, tjErrorCode, "tjGetErrorCode");
        Bind(jpeg, tjDestroy, "tjDestroy");

        HMODULE wuffs = LoadAnyLocal({ L"wuffs.dll" }, "wuffs_decode_png");
        Bind(wuffs, pngInfo, "wuffs_get_png_info");
        Bind(wuffs, pngDecode, "wuffs_decode_png");
        Bind(wuffs, gifInfo, "wuffs_get_gif_info");
        Bind(wuffs, gifDecode, "wuffs_decode_gif");
        Bind(wuffs, webpInfo, "wuffs_get_webp_info");
        Bind(wuffs, webpDecode, "wuffs_decode_webp");
        Bind(wuffs, wuffsFree, "wuffs_free_buffer");
        Bind(wuffs, gifOpen, "wuffs_gif_anim_open");
        Bind(wuffs, webpOpen, "wuffs_webp_anim_open");
        Bind(wuffs, animNext, "wuffs_anim_next_frame");
        Bind(wuffs, animRewind, "wuffs_anim_rewind");
        Bind(wuffs, animClose, "wuffs_anim_close");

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
    }
};

static const Codecs& GetCodecs()
{
    static Codecs codecs;
    return codecs;
}

// ================================================================ Images

static bool SizeAllowed(long long w, long long h)
{
    return w > 0 && h > 0 && w <= 65535 && h <= 65535 && w * h <= kMaxPixels;
}

struct Image {
    int width = 0, height = 0;
    std::vector<BYTE> pixels; // top-down BGRA

    bool Allocate(long long w, long long h)
    {
        if (!SizeAllowed(w, h)) return false;
        width = (int)w;
        height = (int)h;
        pixels.resize((size_t)(w * h) * 4);
        return true;
    }
};

// Exact x / 255 for x up to 255 * 255, without a division.
static inline unsigned Div255(unsigned x) { return (x + 1 + (x >> 8)) >> 8; }

// Puts transparency on white.
static void FlattenAlpha(Image& img)
{
    BYTE* p = img.pixels.data();
    for (BYTE* end = p + img.pixels.size(); p != end; p += 4) {
        const unsigned a = p[3];
        if (a == 255) continue;
        const unsigned white = 255 - a;
        p[0] = (BYTE)(Div255(p[0] * a) + white);
        p[1] = (BYTE)(Div255(p[1] * a) + white);
        p[2] = (BYTE)(Div255(p[2] * a) + white);
        p[3] = 255;
    }
}

// ================================================================ PDF (pdfium.dll)

// These must match the structures in PDFium's public headers.
struct PdfFileAccess {
    unsigned long length;
    int (*getBlock)(void*, unsigned long, unsigned char*, unsigned long);
    void* param;
};
struct PdfSizeF {
    float width, height;
};
// FPDF_FORMFILLINFO: a version number followed by optional callbacks, all left empty.
// Deliberately larger than the real structure.
struct PdfFormInfo {
    int version;
    void* callbacks[64];
};

struct Pdfium {
    void (__stdcall* init)();
    void* (__stdcall* load)(PdfFileAccess*, const char*);
    void (__stdcall* close)(void*);
    int (__stdcall* pageCount)(void*);
    int (__stdcall* pageSize)(void*, int, PdfSizeF*);
    void* (__stdcall* loadPage)(void*, int);
    void (__stdcall* closePage)(void*);
    void* (__stdcall* bitmapCreate)(int, int, int, void*, int);
    void (__stdcall* bitmapFill)(void*, int, int, int, int, unsigned long);
    void (__stdcall* bitmapDestroy)(void*);
    void (__stdcall* render)(void*, void*, int, int, int, int, int, int);
    // Optional: draws the contents of form fields.
    void* (__stdcall* formInit)(void*, PdfFormInfo*);
    void (__stdcall* formExit)(void*);
    void (__stdcall* formDraw)(void*, void*, void*, int, int, int, int, int, int);
    void (__stdcall* formPageLoaded)(void*, void*);
    void (__stdcall* formPageClosing)(void*, void*);
    bool ok = false, forms = false;

    Pdfium()
    {
        HMODULE dll = LoadAnyLocal({ L"pdfium.dll" }, "FPDF_LoadCustomDocument");
        Bind(dll, init, "FPDF_InitLibrary");
        Bind(dll, load, "FPDF_LoadCustomDocument");
        Bind(dll, close, "FPDF_CloseDocument");
        Bind(dll, pageCount, "FPDF_GetPageCount");
        Bind(dll, pageSize, "FPDF_GetPageSizeByIndexF");
        Bind(dll, loadPage, "FPDF_LoadPage");
        Bind(dll, closePage, "FPDF_ClosePage");
        Bind(dll, bitmapCreate, "FPDFBitmap_CreateEx");
        Bind(dll, bitmapFill, "FPDFBitmap_FillRect");
        Bind(dll, bitmapDestroy, "FPDFBitmap_Destroy");
        Bind(dll, render, "FPDF_RenderPageBitmap");
        Bind(dll, formInit, "FPDFDOC_InitFormFillEnvironment");
        Bind(dll, formExit, "FPDFDOC_ExitFormFillEnvironment");
        Bind(dll, formDraw, "FPDF_FFLDraw");
        Bind(dll, formPageLoaded, "FORM_OnAfterLoadPage");
        Bind(dll, formPageClosing, "FORM_OnBeforeClosePage");
        ok = init && load && close && pageCount && pageSize && loadPage && closePage &&
             bitmapCreate && bitmapFill && bitmapDestroy && render;
        forms = formInit && formExit && formDraw && formPageLoaded && formPageClosing;
        if (ok) init();
    }
};

static const Pdfium& GetPdfium()
{
    static Pdfium pdfium;
    return pdfium;
}

// PDFium is not thread-safe, so every call into it is made while holding this lock.
struct PdfLock {
    struct Mutex {
        CRITICAL_SECTION cs;
        Mutex() { InitializeCriticalSection(&cs); }
    };
    static CRITICAL_SECTION* Get()
    {
        static Mutex mutex;
        return &mutex.cs;
    }
    PdfLock() { EnterCriticalSection(Get()); }
    ~PdfLock() { LeaveCriticalSection(Get()); }
    PdfLock(const PdfLock&) = delete;
    PdfLock& operator=(const PdfLock&) = delete;
};

// One open PDF, read from a file or from memory. A file is read on demand and may
// still be renamed or deleted.
struct PdfDocument {
    HANDLE file = INVALID_HANDLE_VALUE;
    std::shared_ptr<std::vector<BYTE>> data; // used when opened from memory
    PdfFileAccess access = {};
    PdfFormInfo formInfo = {};
    void* doc = nullptr;
    void* form = nullptr;
    int pages = 0;

    PdfDocument() = default;
    PdfDocument(const PdfDocument&) = delete;
    PdfDocument& operator=(const PdfDocument&) = delete;

    ~PdfDocument()
    {
        if (doc) {
            PdfLock lock;
            if (form) GetPdfium().formExit(form);
            GetPdfium().close(doc);
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }

    static int ReadBlock(void* param, unsigned long position, unsigned char* buffer,
                         unsigned long size)
    {
        OVERLAPPED at = {};
        at.Offset = position;
        DWORD got = 0;
        return ReadFile(static_cast<HANDLE>(param), buffer, size, &got, &at) && got == size;
    }

    static int ReadMemory(void* param, unsigned long position, unsigned char* buffer,
                          unsigned long size)
    {
        const std::vector<BYTE>& bytes = *static_cast<const std::vector<BYTE>*>(param);
        if (position > bytes.size() || size > bytes.size() - position) return 0;
        memcpy(buffer, bytes.data() + position, size);
        return 1;
    }

    // Fails for damaged and password-protected files.
    bool Open(const wchar_t* path)
    {
        if (!GetPdfium().ok) return false;
        file = CreateFileW(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 0xFFFFFFFFLL)
            return false;
        access = { (unsigned long)size.QuadPart, ReadBlock, file };
        return LoadDocument();
    }

    bool OpenMemory(std::shared_ptr<std::vector<BYTE>> bytes)
    {
        if (!GetPdfium().ok || !bytes || bytes->empty() ||
            (unsigned long long)bytes->size() > 0xFFFFFFFFULL)
            return false;
        data = std::move(bytes);
        access = { (unsigned long)data->size(), ReadMemory, data.get() };
        return LoadDocument();
    }

    bool LoadDocument()
    {
        const Pdfium& api = GetPdfium();
        PdfLock lock;
        doc = api.load(&access, nullptr);
        if (!doc) return false;
        pages = api.pageCount(doc);
        if (api.forms) {
            formInfo.version = 2;
            form = api.formInit(doc, &formInfo);
        }
        return pages > 0;
    }

    // Pixel size of a page scaled to fit inside the box, or to cover it.
    // Returns 0 x 0 on failure.
    SIZE PageSize(int index, SIZE box, bool cover, long long maxPixels = kMaxPixels) const
    {
        PdfSizeF points = {};
        {
            PdfLock lock;
            if (!GetPdfium().pageSize(doc, index, &points)) return {};
        }
        const double w = points.width, h = points.height;
        if (!(w > 0 && h > 0)) return {};
        const double sx = box.cx / w, sy = box.cy / h;
        double scale = cover ? std::max(sx, sy) : std::min(sx, sy);
        scale = std::min({ scale, sqrt(maxPixels / (w * h)) * 0.999,
                           65535.0 / w, 65535.0 / h });
        return { std::max(1L, (LONG)(w * scale + 0.5)),
                 std::max(1L, (LONG)(h * scale + 0.5)) };
    }

    // Renders a page on white at exactly the given size.
    bool Render(int index, SIZE size, Image& img, const volatile bool& stop) const
    {
        if (!img.Allocate(size.cx, size.cy)) return false;
        const Pdfium& api = GetPdfium();
        PdfLock lock;
        if (stop) return false; // may have waited a while for the lock

        void* page = api.loadPage(doc, index);
        if (!page) return false;
        if (form) api.formPageLoaded(page, form);

        const int w = img.width, h = img.height;
        void* bitmap = api.bitmapCreate(w, h, 4 /* BGRA */, img.pixels.data(), w * 4);
        if (bitmap) {
            api.bitmapFill(bitmap, 0, 0, w, h, 0xFFFFFFFF);
            api.render(bitmap, page, 0, 0, w, h, 0, 0x01 /* annotations */);
            if (form) api.formDraw(form, bitmap, page, 0, 0, w, h, 0, 0x01);
            api.bitmapDestroy(bitmap);
        }

        if (form) api.formPageClosing(page, form);
        api.closePage(page);
        return bitmap != nullptr;
    }
};

// ================================================================ Animation decoder

// Decodes one frame at a time. wuffs.dll keeps the composited canvas.
struct AnimPlayer {
    std::shared_ptr<std::vector<BYTE>> data; // borrowed by the handle until closed
    void* handle = nullptr;
    Image canvas; // the most recently decoded frame
    size_t count = 0; // number of frames
    size_t next = 0; // index of the next frame to decode
    UINT delay = 100; // duration of the decoded frame, in milliseconds

    AnimPlayer() = default;
    AnimPlayer(const AnimPlayer&) = delete;
    AnimPlayer& operator=(const AnimPlayer&) = delete;

    ~AnimPlayer()
    {
        if (handle) GetCodecs().animClose(handle);
    }

    // Prepares the decoder and decodes frame 0.
    bool Open(std::shared_ptr<std::vector<BYTE>> bytes, WuffsOpenFn open,
              uint32_t width, uint32_t height, uint32_t frames,
              const volatile bool& stop)
    {
        const Codecs& c = GetCodecs();
        if (!open || !c.animNext || !c.animRewind || !c.animClose) return false;
        data = std::move(bytes);
        if (!canvas.Allocate(width, height)) return false;
        handle = open(data->data(), data->size());
        count = frames;
        return handle && Step(stop);
    }

    bool Rewind()
    {
        if (!GetCodecs().animRewind(handle)) return false;
        next = 0;
        return true;
    }

    // Decodes frame 'next' into the canvas.
    bool Step(const volatile bool& stop)
    {
        if (stop || !handle || next >= count) return false;
        WuffsFrame info = {};
        if (GetCodecs().animNext(handle, canvas.pixels.data(), canvas.pixels.size(),
                                 (size_t)canvas.width * 4, &info) != 1)
            return false;
        // Like web browsers, treat very short delays as 100 ms.
        delay = info.duration_ms > 10 ? info.duration_ms : 100u;
        FlattenAlpha(canvas); // our copy only; the DLL keeps its own canvas
        ++next;
        return !stop;
    }
};

// ================================================================ Pictures

struct Picture {
    Image full; // no larger than zoom needs; frame 0 of an animation
    Image fit; // copy scaled to the view; empty if not needed
    SIZE source = {}; // true image size
    std::shared_ptr<AnimPlayer> anim; // set for animations only
    uint32_t loops = 0; // 0 = forever

    bool Animated() const { return anim != nullptr; }
};

// ================================================================ Scaling math

// The size an image is shown at inside a box: shrunk if needed, never enlarged.
// Used for both pre-scaling and drawing, so the two always match exactly.
static SIZE FitSize(SIZE img, SIZE box)
{
    if (img.cx <= box.cx && img.cy <= box.cy) return img;
    const long long iw = img.cx, ih = img.cy, bw = box.cx, bh = box.cy;
    if (iw * bh >= ih * bw)
        return { (LONG)bw, std::max(1L, (LONG)((ih * bw + iw / 2) / iw)) };
    return { std::max(1L, (LONG)((iw * bh + ih / 2) / ih)), (LONG)bh };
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

// Fast 2 x 2 average.
static Image Halve(const Image& src)
{
    Image out;
    if (!out.Allocate(src.width / 2, src.height / 2)) return out;
    const size_t row = (size_t)src.width * 4;
    for (int y = 0; y < out.height; ++y) {
        const BYTE* a = &src.pixels[(size_t)y * 2 * row];
        const BYTE* b = a + row;
        BYTE* o = &out.pixels[(size_t)y * out.width * 4];
        int x = 0;
#ifdef VIEWER_SSE2
        const __m128i zero = _mm_setzero_si128(), two = _mm_set1_epi16(2);
        for (; x + 2 <= out.width; x += 2, a += 16, b += 16, o += 8) {
            const __m128i ra = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a));
            const __m128i rb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b));
            const __m128i lo = _mm_add_epi16(_mm_unpacklo_epi8(ra, zero),
                                             _mm_unpacklo_epi8(rb, zero));
            const __m128i hi = _mm_add_epi16(_mm_unpackhi_epi8(ra, zero),
                                             _mm_unpackhi_epi8(rb, zero));
            __m128i sum = _mm_add_epi16(_mm_unpacklo_epi64(lo, hi),
                                        _mm_unpackhi_epi64(lo, hi));
            sum = _mm_srli_epi16(_mm_add_epi16(sum, two), 2);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(o), _mm_packus_epi16(sum, zero));
        }
#endif
        for (; x < out.width; ++x, a += 8, b += 8, o += 4)
            for (int k = 0; k < 4; ++k)
                o[k] = (BYTE)((a[k] + a[k + 4] + b[k] + b[k + 4] + 2) >> 2);
    }
    return out;
}

// Area-averaging downscale. Requires dst to be no larger than src in either direction.
// A source pixel is dst.width units wide and a destination pixel src.width units wide
// (likewise vertically). Column weights are computed once, and the final division is
// replaced by a fixed-point multiplication.
static bool Downscale(const Image& src, Image& dst, const volatile bool& stop)
{
    struct Span { uint32_t offset, first, second; };
    const uint64_t sw = src.width, sh = src.height, dw = dst.width, dh = dst.height;
    const uint64_t total = sw * sh;
    const uint64_t inverse = ((1ULL << 40) + total / 2) / total;

    std::vector<Span> columns((size_t)sw);
    uint64_t dx = 0;
    for (uint64_t sx = 0; sx < sw; ++sx) {
        const uint64_t begin = sx * dw, end = begin + dw, edge = (dx + 1) * sw;
        columns[(size_t)sx] = { (uint32_t)(dx * 4), (uint32_t)(std::min(end, edge) - begin),
                                end > edge ? (uint32_t)(end - edge) : 0u };
        if (end >= edge) ++dx;
    }

    std::vector<uint32_t> row((size_t)dw * 4);
    std::vector<uint64_t> sum((size_t)dw * 4, 0);
    size_t dy = 0;

    for (uint64_t sy = 0; sy < sh; ++sy) {
        if (stop) return false;

        std::fill(row.begin(), row.end(), 0u);
        const BYTE* p = &src.pixels[(size_t)(sy * sw * 4)];
        for (const Span& s : columns) {
            uint32_t* r = &row[s.offset];
            for (int k = 0; k < 4; ++k) r[k] += p[k] * s.first;
            if (s.second)
                for (int k = 0; k < 4; ++k) r[k + 4] += p[k] * s.second;
            p += 4;
        }

        const uint64_t begin = sy * dh, end = begin + dh, edge = (dy + 1) * sh;
        const uint64_t first = std::min(end, edge) - begin;
        for (size_t i = 0; i < sum.size(); ++i) sum[i] += row[i] * first;
        if (end >= edge) {
            BYTE* out = &dst.pixels[dy * (size_t)dw * 4];
            const uint64_t second = end - edge;
            for (size_t i = 0; i < sum.size(); ++i) {
                out[i] = (BYTE)((sum[i] * inverse + (1ULL << 39)) >> 40);
                sum[i] = row[i] * second;
            }
            ++dy;
        }
    }
    return true;
}

// Writes a smaller copy of src at exactly the given size, which must not exceed src.
static bool Resample(const Image& src, SIZE size, Image& out, const volatile bool& stop)
{
    Image half;
    const Image* from = &src;
    while (!stop && from->width >= size.cx * 2 && from->height >= size.cy * 2) {
        Image next = Halve(*from);
        half = std::move(next);
        from = &half;
    }
    if (stop) return false;
    if (from == &half && half.width == size.cx && half.height == size.cy) {
        out = std::move(half);
        return true;
    }
    return out.Allocate(size.cx, size.cy) && Downscale(*from, out, stop);
}

// Zoom shows an image at the size that covers the screen, so more pixels than that
// are never seen. Dropping them here lets zoom copy pixels 1:1.
static void CapToScreen(Picture& pic, SIZE screen, const volatile bool& stop)
{
    if (pic.Animated()) return;
    const double scale = CoverScale(pic.full, screen.cx, screen.cy);
    if (scale >= 1.0) return;
    Image out;
    if (Resample(pic.full, Scaled(pic.full, scale), out, stop)) pic.full = std::move(out);
}

// Builds the copy that is drawn 1:1 in a view of the given box size.
static void Shrink(Picture& pic, SIZE box, const volatile bool& stop)
{
    pic.fit = Image();
    if (pic.Animated()) return; // animations are drawn from the full frames
    const SIZE size = FitSize(pic.source, box);
    if (size.cx >= pic.full.width || size.cy >= pic.full.height) return;
    if (!Resample(pic.full, size, pic.fit, stop)) pic.fit = Image();
}

// ================================================================ PSD (psd_sdk.dll)

// These must match psd_info and psd_layer_info in the DLL.
struct PsdInfo {
    uint32_t width, height, channels, bits;
    uint32_t colorMode, version, layerCount, alphaCount;
    uint8_t hasIcc, hasXmp, hasThumbnail, hasMerged, hasTransparency, reserved[3];
};
struct PsdLayerInfo {
    uint32_t index;
    int32_t parent;
    uint32_t depth, type; // 1 open folder, 2 closed folder, 3 section divider
    int32_t left, top, right, bottom;
    uint8_t opacity, fill, visible, clipping;
    uint32_t blend;
    uint8_t hasUserMask, hasVectorMask;
    int32_t userLeft, userTop, userRight, userBottom;
    uint8_t userColor, userDensity;
    double userFeather;
    int32_t vectorLeft, vectorTop, vectorRight, vectorBottom;
    uint8_t vectorColor, vectorDensity;
    double vectorFeather;
    uint32_t channelCount;
    uint8_t passThrough, reserved[3];
    uint32_t id;
    int32_t smartObject;
};
static_assert(sizeof(PsdInfo) == 40, "psd_info ABI");
static_assert(sizeof(PsdLayerInfo) == 120, "psd_layer_info ABI");

typedef int (__stdcall* PsdCompositeFn)(const void*, uint8_t*, size_t, size_t,
                                        uint8_t*, size_t, uint32_t*, uint32_t*);
typedef int (__stdcall* PsdLayerFn)(const void*, uint32_t, uint8_t*, size_t, size_t,
                                    uint8_t*, size_t, uint32_t*, uint32_t*);

struct PsdApi {
    void* (__stdcall* open)(const uint8_t*, size_t);
    void (__stdcall* close)(void*);
    int (__stdcall* info)(const void*, PsdInfo*);
    int (__stdcall* layerInfo)(const void*, uint32_t, PsdLayerInfo*);
    int (__stdcall* layerName)(const void*, uint32_t, char*, size_t, size_t*);
    int (__stdcall* compositeWork)(const void*, size_t*);
    int (__stdcall* layerWork)(const void*, uint32_t, size_t*);
    PsdCompositeFn composite;
    PsdLayerFn layer, userMask, vectorMask;
    bool ok = false;

    PsdApi()
    {
        HMODULE dll = LoadAnyLocal({ L"psd_sdk.dll" }, "psd_open");
        Bind(dll, open, "psd_open");
        Bind(dll, close, "psd_close");
        Bind(dll, info, "psd_get_info");
        Bind(dll, layerInfo, "psd_get_layer_info");
        Bind(dll, layerName, "psd_get_layer_name");
        Bind(dll, compositeWork, "psd_get_composite_workbuf_len");
        Bind(dll, layerWork, "psd_get_layer_workbuf_len");
        Bind(dll, composite, "psd_decode_composite_into");
        Bind(dll, layer, "psd_decode_layer_into");
        Bind(dll, userMask, "psd_decode_layer_user_mask_into");
        Bind(dll, vectorMask, "psd_decode_layer_vector_mask_into");
        ok = open && close && info && layerInfo && layerName && compositeWork &&
             layerWork && composite && layer && userMask && vectorMask;
    }
};

static const PsdApi& GetPsd()
{
    static PsdApi api;
    return api;
}

static constexpr uint32_t Tag(const char (&s)[5])
{
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8) | (uint32_t)(uint8_t)s[3];
}

// Photoshop's separable blend modes: b is the backdrop, s the layer, both 0..255.
// Modes not listed here are drawn as Normal.
static int BlendChannel(uint32_t mode, int b, int s)
{
    auto multiply = [](int x, int y) { return (int)Div255(x * y); };
    auto screen = [&](int x, int y) { return x + y - multiply(x, y); };
    auto hard = [](int x, int y) {
        return y <= 127 ? (int)Div255(2 * y * x)
                        : 255 - (int)Div255(2 * (255 - y) * (255 - x));
    };
    auto dodge = [](int x, int y) {
        return x == 0 ? 0 : y >= 255 ? 255 : std::min(255, x * 255 / (255 - y));
    };
    auto burn = [](int x, int y) {
        return x == 255 ? 255 : y <= 0 ? 0 : 255 - std::min(255, (255 - x) * 255 / y);
    };

    switch (mode) {
    case Tag("mul "): return multiply(b, s);
    case Tag("scrn"): return screen(b, s);
    case Tag("over"): return hard(s, b);
    case Tag("hLit"): return hard(b, s);
    case Tag("dark"): return std::min(b, s);
    case Tag("lite"): return std::max(b, s);
    case Tag("div "): return dodge(b, s);
    case Tag("idiv"): return burn(b, s);
    case Tag("lbrn"): return std::max(0, b + s - 255);
    case Tag("lddg"): return std::min(255, b + s);
    case Tag("vLit"): return s < 128 ? burn(b, 2 * s) : dodge(b, 2 * (s - 128));
    case Tag("lLit"): return std::clamp(b + 2 * s - 255, 0, 255);
    case Tag("pLit"): return s < 128 ? std::min(b, 2 * s) : std::max(b, 2 * s - 255);
    case Tag("hMix"): return b + s >= 255 ? 255 : 0;
    case Tag("diff"): return b > s ? b - s : s - b;
    case Tag("smud"): return std::max(0, b + s - 2 * multiply(b, s));
    case Tag("fsub"): return std::max(0, b - s);
    case Tag("fdiv"): return s == 0 ? 255 : std::min(255, b * 255 / s);
    case Tag("sLit"): {
        const double x = b / 255.0, y = s / 255.0;
        const double d = x <= 0.25 ? ((16 * x - 12) * x + 4) * x : sqrt(x);
        const double r = y <= 0.5 ? x - (1 - 2 * y) * x * (1 - x)
                                  : x + (2 * y - 1) * (d - x);
        return std::clamp((int)(r * 255 + 0.5), 0, 255);
    }
    default: return s;
    }
}

// Composites premultiplied src onto premultiplied dst at (left, top).
// 'atop' is used for clipping layers: the destination keeps its own transparency.
static void BlendOnto(Image& dst, const Image& src, int left, int top, uint32_t mode,
                      unsigned opacity, bool atop)
{
    const int x0 = std::max(0, left), y0 = std::max(0, top);
    const int x1 = std::min(dst.width, left + src.width);
    const int y1 = std::min(dst.height, top + src.height);
    const bool normal = mode == Tag("norm") && !atop;

    for (int y = y0; y < y1; ++y) {
        const BYTE* s = &src.pixels[((size_t)(y - top) * src.width + (x0 - left)) * 4];
        BYTE* d = &dst.pixels[((size_t)y * dst.width + x0) * 4];
        for (int x = x0; x < x1; ++x, s += 4, d += 4) {
            const unsigned as = Div255(s[3] * opacity);
            if (!as) continue;
            const unsigned ab = d[3];
            if (atop && !ab) continue;
            for (int k = 0; k < 3; ++k) {
                const unsigned ps = Div255(s[k] * opacity);
                unsigned value;
                if (normal) {
                    value = ps + Div255(d[k] * (255 - as));
                } else {
                    const int cs = (int)std::min(255u, ps * 255 / as);
                    const int cb = ab ? (int)std::min(255u, d[k] * 255u / ab) : 0;
                    value = Div255(d[k] * (255 - as)) +
                            Div255(Div255(as * ab) * BlendChannel(mode, cb, cs));
                    if (!atop) value += Div255(ps * (255 - ab));
                }
                d[k] = (BYTE)std::min(255u, value);
            }
            if (!atop) d[3] = (BYTE)std::min(255u, as + Div255(ab * (255 - as)));
        }
    }
}

struct PsdMask {
    RECT rc = {};
    unsigned outside = 0, density = 255;
    std::vector<uint8_t> pixels;

    // Coverage at a canvas position.
    unsigned At(int x, int y) const
    {
        unsigned value = outside;
        if (!pixels.empty() && x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom)
            value = pixels[(size_t)(y - rc.top) * Width(rc) + (x - rc.left)];
        return 255 - Div255((255 - value) * density);
    }
};

struct PsdLayer {
    PsdLayerInfo info = {};
    std::wstring name;
    bool Group() const { return info.type == 1 || info.type == 2; }
};

// A decoded layer: premultiplied pixels and their position on the output canvas.
struct PsdPatch {
    int x = 0, y = 0;
    Image image;
};

// One open PSD or PSB. Used by the session thread only, except for 'layers' and
// 'children', which never change after loading.
struct PsdDocument {
    std::shared_ptr<std::vector<BYTE>> data; // borrowed by the handle until closed
    void* handle = nullptr;
    int width = 0, height = 0; // canvas size
    bool merged = false; // the file holds a flattened image
    std::vector<PsdLayer> layers; // bottom to top
    std::vector<std::vector<int>> children; // [0] = root, [i + 1] = group i
    std::vector<std::shared_ptr<PsdPatch>> patches;
    size_t cached = 0;
    double scale = 1.0; // canvas to output
    SIZE out = {};

    PsdDocument() = default;
    PsdDocument(const PsdDocument&) = delete;
    PsdDocument& operator=(const PsdDocument&) = delete;
    ~PsdDocument() { if (handle) GetPsd().close(handle); }

    // Reads the file, unless 'data' was already filled from an archive.
    bool Load(const wchar_t* path, SIZE screen)
    {
        const PsdApi& api = GetPsd();
        if (!data) {
            data = std::make_shared<std::vector<BYTE>>();
            const long long total = ReadStart(path, *data, kMaxPsdBytes);
            if (total <= 0 || total > (long long)kMaxPsdBytes) return false;
        }
        if (data->empty() || data->size() > kMaxPsdBytes) return false;
        handle = api.open(data->data(), data->size());
        PsdInfo info = {};
        if (!handle || !api.info(handle, &info) || !SizeAllowed(info.width, info.height))
            return false;
        width = (int)info.width;
        height = (int)info.height;
        merged = info.hasMerged != 0;

        scale = std::min(1.0, std::max((double)screen.cx / width,
                                       (double)screen.cy / height));
        out = { std::max(1L, (LONG)(width * scale + 0.5)),
                std::max(1L, (LONG)(height * scale + 0.5)) };

        layers.resize(info.layerCount);
        children.resize((size_t)info.layerCount + 1);
        patches.resize(info.layerCount);
        for (uint32_t i = 0; i < info.layerCount; ++i) {
            PsdLayer& layer = layers[i];
            if (!api.layerInfo(handle, i, &layer.info)) return false;
            layer.name = Name(i);
            const int parent = layer.info.parent;
            if (layer.info.type != 3 && parent >= -1 && parent < (int)info.layerCount)
                children[(size_t)(parent + 1)].push_back((int)i);
        }
        return true;
    }

    std::wstring Name(uint32_t i) const
    {
        size_t size = 0;
        if (!GetPsd().layerName(handle, i, nullptr, 0, &size) || size <= 1) return L"";
        std::string utf(size, '\0');
        if (!GetPsd().layerName(handle, i, &utf[0], size, &size)) return L"";
        const int count = MultiByteToWideChar(CP_UTF8, 0, utf.c_str(), -1, nullptr, 0);
        if (count <= 1) return L"";
        std::wstring name((size_t)count, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf.c_str(), -1, &name[0], count);
        name.resize((size_t)count - 1);
        // Trailing blanks would keep the text away from the right edge of the panel.
        while (!name.empty() &&
               (name.back() <= L' ' || name.back() == 0x00A0 || name.back() == 0x3000))
            name.pop_back();
        return name;
    }

    // Visibility as saved in the file.
    std::vector<char> Defaults() const
    {
        std::vector<char> visible;
        for (const PsdLayer& layer : layers) visible.push_back(layer.info.visible ? 1 : 0);
        return visible;
    }

    void AddMask(std::vector<PsdMask>& masks, uint32_t i, PsdLayerFn decode, RECT rc,
                 unsigned color, unsigned density) const
    {
        PsdMask mask;
        mask.rc = rc;
        mask.outside = color;
        mask.density = density;
        const long long w = (long long)rc.right - rc.left, h = (long long)rc.bottom - rc.top;
        if (w > 0 && h > 0) {
            size_t need = 0;
            if (!SizeAllowed(w, h) || !GetPsd().layerWork(handle, i, &need)) return;
            std::vector<uint8_t> work(need);
            mask.pixels.resize((size_t)(w * h));
            if (!decode(handle, i, mask.pixels.data(), mask.pixels.size(), (size_t)w,
                        work.data(), work.size(), nullptr, nullptr))
                return;
        }
        masks.push_back(std::move(mask));
    }

    std::vector<PsdMask> Masks(int i) const
    {
        const PsdLayerInfo& n = layers[i].info;
        std::vector<PsdMask> masks;
        if (n.hasUserMask)
            AddMask(masks, i, GetPsd().userMask,
                    { n.userLeft, n.userTop, n.userRight, n.userBottom },
                    n.userColor, n.userDensity);
        if (n.hasVectorMask)
            AddMask(masks, i, GetPsd().vectorMask,
                    { n.vectorLeft, n.vectorTop, n.vectorRight, n.vectorBottom },
                    n.vectorColor, n.vectorDensity);
        return masks;
    }

    static unsigned Coverage(const std::vector<PsdMask>& masks, int x, int y)
    {
        unsigned value = 255;
        for (const PsdMask& m : masks) value = Div255(value * m.At(x, y));
        return value;
    }

    // Decodes a layer once: cropped to the canvas, masked, and scaled to the output.
    // Returns null for layers without pixels, such as adjustment layers.
    std::shared_ptr<PsdPatch> Patch(int i, const volatile bool& stop)
    {
        if (patches[i]) return patches[i];
        const PsdLayerInfo& n = layers[i].info;
        const long long w = (long long)n.right - n.left, h = (long long)n.bottom - n.top;
        const RECT canvas = { 0, 0, width, height };
        const RECT bounds = { n.left, n.top, n.right, n.bottom };
        RECT crop;
        if (!SizeAllowed(w, h) || !IntersectRect(&crop, &canvas, &bounds)) return nullptr;

        size_t need = 0;
        Image whole, cropped;
        if (!GetPsd().layerWork(handle, i, &need) || !whole.Allocate(w, h)) return nullptr;
        std::vector<uint8_t> work(need);
        if (!GetPsd().layer(handle, i, whole.pixels.data(), whole.pixels.size(),
                            (size_t)w * 4, work.data(), work.size(), nullptr, nullptr))
            return nullptr;

        const std::vector<PsdMask> masks = Masks(i);
        if (!cropped.Allocate(Width(crop), Height(crop))) return nullptr;
        for (int y = crop.top; y < crop.bottom; ++y) {
            if (stop) return nullptr;
            const BYTE* s = &whole.pixels[((size_t)(y - n.top) * (size_t)w +
                                           (size_t)(crop.left - n.left)) * 4];
            BYTE* d = &cropped.pixels[(size_t)(y - crop.top) * cropped.width * 4];
            for (int x = crop.left; x < crop.right; ++x, s += 4, d += 4) {
                unsigned a = s[3];
                if (!masks.empty()) a = Div255(a * Coverage(masks, x, y));
                for (int k = 0; k < 3; ++k) d[k] = (BYTE)Div255(s[k] * a);
                d[3] = (BYTE)a;
            }
        }

        auto patch = std::make_shared<PsdPatch>();
        patch->x = (int)(crop.left * scale + 0.5);
        patch->y = (int)(crop.top * scale + 0.5);
        const SIZE size = {
            std::max(1L, (LONG)((int)(crop.right * scale + 0.5) - patch->x)),
            std::max(1L, (LONG)((int)(crop.bottom * scale + 0.5) - patch->y)) };
        if (size.cx == cropped.width && size.cy == cropped.height)
            patch->image = std::move(cropped);
        else if (!Resample(cropped, size, patch->image, stop))
            return nullptr;

        if (cached + patch->image.pixels.size() <= kPsdCacheBytes) {
            cached += patch->image.pixels.size();
            patches[i] = patch;
        }
        return patch;
    }

    // Mixes 'changed' into 'canvas' by opacity and masks. Used for pass-through groups
    // (changed = canvas with the group applied).
    void Mix(Image& canvas, const Image& changed, unsigned opacity,
             const std::vector<PsdMask>& masks) const
    {
        for (int y = 0; y < canvas.height; ++y) {
            for (int x = 0; x < canvas.width; ++x) {
                const size_t at = ((size_t)y * canvas.width + x) * 4;
                unsigned m = opacity;
                if (!masks.empty())
                    m = Div255(m * Coverage(masks, (int)((x + 0.5) / scale),
                                            (int)((y + 0.5) / scale)));
                for (int k = 0; k < 4; ++k)
                    canvas.pixels[at + k] = (BYTE)std::min(255u,
                        Div255(canvas.pixels[at + k] * (255 - m)) +
                        Div255(changed.pixels[at + k] * m));
            }
        }
    }

    // Draws one layer or group by itself into a transparent, canvas-sized image.
    bool Isolate(int i, Image& into, unsigned opacity, const std::vector<char>& visible,
                 const volatile bool& stop)
    {
        if (!into.Allocate(out.cx, out.cy)) return false;
        if (!layers[i].Group()) {
            if (auto patch = Patch(i, stop))
                BlendOnto(into, patch->image, patch->x, patch->y, Tag("norm"),
                          opacity, false);
            return !stop;
        }
        if (!RenderGroup(i, into, visible, stop)) return false;
        const std::vector<PsdMask> masks = Masks(i);
        if (masks.empty()) return true;
        for (int y = 0; y < into.height; ++y) {
            for (int x = 0; x < into.width; ++x) {
                BYTE* p = &into.pixels[((size_t)y * into.width + x) * 4];
                const unsigned m = Coverage(masks, (int)((x + 0.5) / scale),
                                            (int)((y + 0.5) / scale));
                for (int k = 0; k < 4; ++k) p[k] = (BYTE)Div255(p[k] * m);
            }
        }
        return true;
    }

    bool RenderGroup(int parent, Image& canvas, const std::vector<char>& visible,
                     const volatile bool& stop)
    {
        const std::vector<int>& list = children[(size_t)(parent + 1)];
        for (size_t j = 0; j < list.size();) {
            if (stop) return false;
            // A base layer and the clipping layers that sit on top of it.
            const int base = list[j];
            const size_t first = j + 1;
            size_t end = first;
            while (end < list.size() && layers[list[end]].info.clipping) ++end;
            j = end;
            if (!visible[base]) continue;

            bool clipped = false;
            for (size_t c = first; c < end; ++c) clipped = clipped || visible[list[c]];
            const PsdLayer& layer = layers[base];
            const unsigned fill = layer.Group() ? 255 : layer.info.fill;

            if (!clipped && !layer.Group()) {
                if (auto patch = Patch(base, stop))
                    BlendOnto(canvas, patch->image, patch->x, patch->y, layer.info.blend,
                              Div255(layer.info.opacity * fill), false);
                continue;
            }
            if (!clipped && layer.info.passThrough) {
                const std::vector<PsdMask> masks = Masks(base);
                if (layer.info.opacity == 255 && masks.empty()) {
                    if (!RenderGroup(base, canvas, visible, stop)) return false;
                } else {
                    Image changed = canvas;
                    if (!RenderGroup(base, changed, visible, stop)) return false;
                    Mix(canvas, changed, layer.info.opacity, masks);
                }
                continue;
            }

            Image isolated;
            if (!Isolate(base, isolated, fill, visible, stop)) return false;
            for (size_t c = first; c < end; ++c) {
                const int i = list[c];
                if (!visible[i]) continue;
                const PsdLayerInfo& n = layers[i].info;
                if (layers[i].Group()) {
                    Image group;
                    if (!Isolate(i, group, 255, visible, stop)) return false;
                    BlendOnto(isolated, group, 0, 0, n.blend, n.opacity, true);
                } else if (auto patch = Patch(i, stop)) {
                    BlendOnto(isolated, patch->image, patch->x, patch->y, n.blend,
                              Div255(n.opacity * n.fill), true);
                }
            }
            const uint32_t mode =
                layer.info.blend == Tag("pass") ? Tag("norm") : layer.info.blend;
            BlendOnto(canvas, isolated, 0, 0, mode, layer.info.opacity, false);
        }
        return !stop;
    }

    // With the saved visibility, the file's own flattened image is used, which is
    // exactly what Photoshop showed. Otherwise the layers are composited here.
    bool Render(const std::vector<char>& visible, Image& img, const volatile bool& stop)
    {
        const PsdApi& api = GetPsd();
        size_t need = 0;
        if (merged && visible == Defaults() && api.compositeWork(handle, &need)) {
            Image whole;
            if (!whole.Allocate(width, height)) return false;
            std::vector<uint8_t> work(need);
            if (api.composite(handle, whole.pixels.data(), whole.pixels.size(),
                              (size_t)width * 4, work.data(), work.size(),
                              nullptr, nullptr)) {
                // Already matted on white.
                for (size_t i = 3; i < whole.pixels.size(); i += 4) whole.pixels[i] = 255;
                if (out.cx == width && out.cy == height) {
                    img = std::move(whole);
                    return true;
                }
                return Resample(whole, out, img, stop);
            }
        }
        if (layers.empty()) return false;

        Image canvas;
        if (!canvas.Allocate(out.cx, out.cy) || !RenderGroup(-1, canvas, visible, stop))
            return false;
        for (size_t i = 0; i < canvas.pixels.size(); i += 4) { // put on white
            BYTE* p = &canvas.pixels[i];
            const unsigned white = 255 - p[3];
            for (int k = 0; k < 3; ++k) p[k] = (BYTE)std::min(255u, p[k] + white);
            p[3] = 255;
        }
        img = std::move(canvas);
        return true;
    }
};

// ================================================================ Decoding

// Decodes at 1/2, 1/4 or 1/8 size if that still covers the screen, so the same
// pixels serve both normal viewing and zoom.
static bool DecodeJpeg(const std::vector<BYTE>& data, Image& img, SIZE screen, SIZE& source)
{
    const Codecs& c = GetCodecs();
    if (!c.tjInit || !c.tjHeader || !c.tjDecode || !c.tjDestroy) return false;
    std::unique_ptr<void, int (*)(void*)> tj(c.tjInit(), c.tjDestroy);
    if (!tj) return false;

    int w = 0, h = 0, sub = 0, space = 0;
    if (c.tjHeader(tj.get(), data.data(), (unsigned long)data.size(),
                   &w, &h, &sub, &space) != 0 || w <= 0 || h <= 0)
        return false;

    int d = 1;
    const double need = std::max((double)screen.cx / w, (double)screen.cy / h);
    while (d < 8 && (1.0 / (d * 2) >= need ||
                     (long long)((w + d - 1) / d) * ((h + d - 1) / d) > kMaxPixels))
        d *= 2;
    source = { w, h };
    if (!img.Allocate((w + d - 1) / d, (h + d - 1) / d)) return false;

    const bool cmyk = space == 3 || space == 4; // CMYK or YCCK
    const int flags = 256 /* fast upsample */ | 2048 /* fast DCT */;
    if (c.tjDecode(tj.get(), data.data(), (unsigned long)data.size(), img.pixels.data(),
                   img.width, img.width * 4, img.height,
                   cmyk ? 11 /* CMYK */ : 8 /* BGRA */, flags) != 0) {
        // Keep images that only raised a warning, such as slightly truncated files.
        if (!c.tjErrorCode || c.tjErrorCode(tj.get()) != 0) return false;
    }

    if (cmyk) { // assumes the usual inverted (Adobe) CMYK
        for (size_t i = 0; i < img.pixels.size(); i += 4) {
            BYTE* p = &img.pixels[i];
            const unsigned k = p[3];
            const BYTE r = (BYTE)Div255(p[0] * k), g = (BYTE)Div255(p[1] * k),
                       b = (BYTE)Div255(p[2] * k);
            p[0] = b;
            p[1] = g;
            p[2] = r;
            p[3] = 255;
        }
    }
    return true;
}

// Reads the PNG dimensions from the header. No pixels are decoded.
static bool ProbePng(const std::vector<BYTE>& data, long long& w, long long& h)
{
    const Codecs& c = GetCodecs();
    uint32_t width = 0, height = 0;
    if (!c.pngInfo || !c.pngInfo(data.data(), data.size(), &width, &height)) return false;
    w = width;
    h = height;
    return true;
}

// Decodes one still image with wuffs.dll to BGRA with straight alpha.
// The caller checks the size first, so the DLL never allocates an oversized image.
static bool DecodeStill(WuffsDecodeFn decode, const std::vector<BYTE>& data, Image& img)
{
    const Codecs& c = GetCodecs();
    if (!decode || !c.wuffsFree) return false;

    uint32_t width = 0, height = 0;
    size_t stride = 0;
    std::unique_ptr<uint8_t, void (__stdcall*)(void*)> out(
        decode(data.data(), data.size(), &width, &height, &stride), c.wuffsFree);
    if (!out || !SizeAllowed(width, height)) return false;

    const size_t row = (size_t)width * 4;
    if (stride < row) return false;

    if (stride == row) { // the usual case: one copy of the whole image
        img.pixels.assign(out.get(), out.get() + row * height);
        img.width = (int)width;
        img.height = (int)height;
    } else {
        if (!img.Allocate(width, height)) return false;
        for (uint32_t y = 0; y < height; ++y)
            memcpy(&img.pixels[y * row], out.get() + y * stride, row);
    }
    return true;
}

static bool DecodePng(const std::vector<BYTE>& data, Image& img)
{
    long long w = 0, h = 0;
    return ProbePng(data, w, h) && SizeAllowed(w, h) &&
           DecodeStill(GetCodecs().pngDecode, data, img);
}

// GIF and WebP, still or animated.
static bool DecodeGifOrWebp(const std::shared_ptr<std::vector<BYTE>>& data, Picture& pic,
                            bool webp, const volatile bool& stop)
{
    const Codecs& c = GetCodecs();
    const WuffsInfoFn info = webp ? c.webpInfo : c.gifInfo;
    if (!info) return false;

    uint32_t w = 0, h = 0, loops = 1, frames = 1;
    int animated = 0;
    if (!info(data->data(), data->size(), &w, &h, &animated, &loops, &frames)) {
        if (webp) return false;
        // A truncated GIF fails the full scan, but its first frame may be intact.
        const BYTE* d = data->data();
        w = d[6] | (d[7] << 8);
        h = d[8] | (d[9] << 8);
        frames = 1;
    }
    if (!SizeAllowed(w, h)) return false;

    if (frames > 1) {
        auto player = std::make_shared<AnimPlayer>();
        if (player->Open(data, webp ? c.webpOpen : c.gifOpen, w, h, frames, stop)) {
            pic.loops = loops;
            pic.full = player->canvas;
            pic.anim = player;
            return !stop;
        }
    }
    // Still image, or an animation that could only show its first frame.
    if (stop || !DecodeStill(webp ? c.webpDecode : c.gifDecode, *data, pic.full))
        return false;
    FlattenAlpha(pic.full);
    return true;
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

static bool Decode(const std::shared_ptr<std::vector<BYTE>>& bytes, Picture& pic,
                   SIZE screen, const volatile bool& stop)
{
    const std::vector<BYTE>& data = *bytes;
    if (stop || data.size() < 12) return false;
    const BYTE* d = data.data();

    bool ok = false;
    if (d[0] == 0xFF && d[1] == 0xD8)
        return DecodeJpeg(data, pic.full, screen, pic.source);

    const bool webp = memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0;
    if (webp || memcmp(d, "GIF8", 4) == 0) {
        ok = DecodeGifOrWebp(bytes, pic, webp, stop); // flattens each frame itself
    } else {
        if (memcmp(d, "\x89PNG", 4) == 0)
            ok = DecodePng(data, pic.full);
        else if ((d[0] == 0xFF && d[1] == 0x0A) || memcmp(d, "\0\0\0\x0CJXL ", 8) == 0)
            ok = DecodeJxl(data, pic.full);
        if (ok) FlattenAlpha(pic.full);
    }
    if (ok) pic.source = { pic.full.width, pic.full.height };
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
    size_t limit = kMaxFileBytes;
    bool Supports(REFIID iid) override { return iid == IID_SeqOutStream; }
    STDMETHODIMP Write(const void* src, UINT32 size, UINT32* processed) override
    {
        const size_t take = std::min<size_t>(size, limit - data.size());
        const BYTE* p = static_cast<const BYTE*>(src);
        try { data.insert(data.end(), p, p + take); }
        catch (...) { return E_OUTOFMEMORY; }
        if (processed) *processed = (UINT32)take;
        return take == size ? S_OK : E_ABORT; // stop once the limit is reached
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
    UINT64 size; // uncompressed
};

// PDF and PSD entries are opened as documents of their own.
static bool IsEmbeddedDocument(const wchar_t* name)
{
    return IsPdf(name) || IsPsd(name);
}

// Entries that can be shown. Documents need their library to be present.
static bool IsArchivePage(const wchar_t* name)
{
    return IsSupportedImage(name) || (IsPdf(name) && GetPdfium().ok) ||
           (IsPsd(name) && GetPsd().ok);
}

static size_t EntryLimit(const wchar_t* name)
{
    return IsPdf(name) ? kMaxPdfBytes : IsPsd(name) ? kMaxPsdBytes : kMaxFileBytes;
}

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
            PROPVARIANT name = {}, isDir = {}, size = {};
            handler->GetProperty(i, 3 /* path */, &name);
            handler->GetProperty(i, 6 /* folder */, &isDir);
            handler->GetProperty(i, 7 /* size */, &size);
            bool folder = isDir.vt == VT_BOOL && isDir.boolVal != VARIANT_FALSE;
            if (!folder && name.vt == VT_BSTR && name.bstrVal &&
                !wcsstr(name.bstrVal, L"__MACOSX") && IsArchivePage(name.bstrVal))
                pages.push_back({ i, name.bstrVal,
                                  size.vt == VT_UI8 ? size.uhVal.QuadPart : 0 });
            PropVariantClear(&name);
            PropVariantClear(&isDir);
            PropVariantClear(&size);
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
    STDMETHODIMP SetOperationResult(INT32) override { return S_OK; }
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

static uint32_t Le24(const BYTE* p) { return p[0] | (p[1] << 8) | (p[2] << 16); }
static uint32_t Le32(const BYTE* p) { return Le24(p) | ((uint32_t)p[3] << 24); }
static uint32_t Be32(const BYTE* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | (p[2] << 8) | p[3];
}

// Reads the image size from encoded data, which may be only the start of a file.
// GIF and WebP headers are read here because the wuffs info calls need whole files.
static bool ProbeData(const std::vector<BYTE>& data, SIZE& size)
{
    if (data.size() < 12) return false;

    const BYTE* d = data.data();
    long long w = 0, h = 0;
    bool ok = false;
    if (d[0] == 0xFF && d[1] == 0xD8) {
        ok = ProbeJpeg(data, w, h);
    } else if (memcmp(d, "\x89PNG", 4) == 0) {
        ok = ProbePng(data, w, h);
    } else if (memcmp(d, "GIF8", 4) == 0) {
        w = d[6] | (d[7] << 8);
        h = d[8] | (d[9] << 8);
        ok = true;
    } else if (data.size() >= 26 && memcmp(d, "8BPS", 4) == 0) {
        h = Be32(d + 14);
        w = Be32(d + 18);
        ok = true;
    } else if (data.size() >= 30 && memcmp(d, "RIFF", 4) == 0 &&
               memcmp(d + 8, "WEBP", 4) == 0) {
        ok = true;
        if (memcmp(d + 12, "VP8X", 4) == 0) {
            w = Le24(d + 24) + 1;
            h = Le24(d + 27) + 1;
        } else if (memcmp(d + 12, "VP8 ", 4) == 0) {
            w = (d[26] | (d[27] << 8)) & 0x3FFF;
            h = (d[28] | (d[29] << 8)) & 0x3FFF;
        } else if (memcmp(d + 12, "VP8L", 4) == 0 && d[20] == 0x2F) {
            const uint32_t bits = Le32(d + 21);
            w = (bits & 0x3FFF) + 1;
            h = ((bits >> 14) & 0x3FFF) + 1;
        } else {
            ok = false;
        }
    } else if ((d[0] == 0xFF && d[1] == 0x0A) || memcmp(d, "\0\0\0\x0CJXL ", 8) == 0) {
        ok = ProbeJxl(data, w, h);
    }

    if (!ok || w <= 0 || h <= 0 || w > 65535 || h > 65535) return false;
    size = { (LONG)w, (LONG)h };
    return true;
}

// Size of the first sorted entry in an archive.
static bool ProbeDimensions(Archive& archive, SIZE screen, SIZE& size)
{
    if (!archive.handler || archive.pages.empty()) return false;

    const Entry& first = archive.pages[0];
    const bool pdf = IsPdf(first.name.c_str());
    // A PDF has to be extracted completely, so large ones are not identified.
    if (pdf && first.size > kProbePdfBytes) return false;

    UINT32 index = first.index;
    ProbeExtractor* callback = new ProbeExtractor(index);
    callback->out->limit = pdf ? kProbePdfBytes : kProbeBytes; // images need the header only
    archive.handler->Extract(&index, 1, 0, callback);
    auto data = std::make_shared<std::vector<BYTE>>();
    data->swap(callback->out->data);
    callback->Release();
    if (!pdf) return ProbeData(*data, size);

    PdfDocument document;
    if (!document.OpenMemory(data)) return false;
    size = document.PageSize(0, screen, false);
    return size.cx > 0;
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
    bool embedded = false; // a PDF or PSD inside a ZIP: extracted here, not decoded
    bool onDemand = false; // too large to extract before it is needed
};

// One open file (a ZIP archive, a PDF, a PSD or a standalone image), or one PDF or
// PSD held in memory after extraction from a ZIP.
struct Session {
    Archive archive; // used for ZIP files only
    std::shared_ptr<PdfDocument> pdf; // used for PDF files only
    std::shared_ptr<PsdDocument> psd; // used for PSD files only
    std::vector<char> wanted; // PSD layer visibility asked for
    uint32_t serial = 0; // counts visibility changes
    HWND notify = nullptr; // told when a PSD has been composited again
    std::wstring path, single; // full path and file name
    Stamp stamp;
    std::vector<Slot> slots;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    std::vector<HANDLE> threads;
    size_t want = 0, stored = 0;
    int dir = 1;
    SIZE box = { 1, 1 }, screen = {};
    bool aborted = false, delivered = false; // extract thread only
    volatile bool stop = false;

    Session()
    {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&cv);
    }
    ~Session()
    {
        Cancel();
        for (HANDLE t : threads) {
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
        }
        DeleteCriticalSection(&cs);
    }

    bool Paged() const { return pdf || !archive.pages.empty(); }

    void Cancel() // does not wait
    {
        EnterCriticalSection(&cs);
        stop = true;
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
    }

    bool Done() const
    {
        for (HANDLE t : threads)
            if (WaitForSingleObject(t, 0) != WAIT_OBJECT_0) return false;
        return true;
    }

    bool Ready()
    {
        EnterCriticalSection(&cs);
        bool ready = slots[want].picture || slots[want].failed;
        LeaveCriticalSection(&cs);
        return ready;
    }

    void SetBox(SIZE size)
    {
        EnterCriticalSection(&cs);
        box = { std::max(1L, size.cx), std::max(1L, size.cy) };
        LeaveCriticalSection(&cs);
    }

    void SetVisibility(HWND window, const std::vector<char>& visible)
    {
        EnterCriticalSection(&cs);
        wanted = visible;
        notify = window;
        ++serial;
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
    }

    std::shared_ptr<Picture> Latest()
    {
        EnterCriticalSection(&cs);
        std::shared_ptr<Picture> result = slots[want].picture;
        LeaveCriticalSection(&cs);
        return result;
    }

    // Window: one page behind and two ahead, in the browsing direction.
    bool Near(size_t p) const
    {
        long long delta = ((long long)p - (long long)want) * dir;
        return delta >= -1 && delta <= 2;
    }

    // First page of the window, most urgent first, that matches; slots.size() if none.
    template <class Pred>
    size_t FirstInWindow(Pred pred) const
    {
        for (int step : { 0, 1, 2, -1 }) {
            size_t p = want + (size_t)(step * dir); // out of range values wrap
            if (p < slots.size() && pred(slots[p])) return p;
        }
        return slots.size();
    }

    const std::wstring& Name(size_t page) const
    {
        return archive.pages.empty() ? single : archive.pages[page].name;
    }

    void Deliver(size_t page, std::vector<BYTE>& data, bool ok)
    {
        EnterCriticalSection(&cs);
        delivered = true;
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

    bool Start(LPTHREAD_START_ROUTINE routine)
    {
        HANDLE t = CreateThread(nullptr, 0, routine, this, 0, nullptr);
        if (!t) return false;
        threads.push_back(t);
        return true;
    }

    // Starts the threads. Standalone files are read in the background too.
    bool Open(const wchar_t* file, SIZE view, SIZE monitor)
    {
        path = file;
        stamp = FileStamp(file);
        const bool zip = IsZip(file);
        if (IsPdf(file)) {
            pdf = std::make_shared<PdfDocument>();
            if (!pdf->Open(file)) return false;
        } else if (IsPsd(file)) {
            if (!GetPsd().ok) return false;
            psd = std::make_shared<PsdDocument>();
        } else if (zip ? !archive.Open(file) : !IsSupportedImage(file)) {
            return false;
        }
        single = PathFindFileNameW(file);
        GetCodecs();
        SetBox(view);
        screen = monitor;
        slots.resize(pdf ? (size_t)pdf->pages : zip ? archive.pages.size() : 1);
        for (size_t i = 0; i < archive.pages.size(); ++i) {
            const Entry& e = archive.pages[i];
            slots[i].embedded = IsEmbeddedDocument(e.name.c_str());
            slots[i].onDemand = slots[i].embedded && e.size > kPrefetchDocBytes;
        }

        // PDFium renders one page at a time, so a single thread is enough.
        if (pdf) return Start(RenderThread);
        if (psd) return Start(PsdThread);

        int decoders = 1;
        if (zip) {
            SYSTEM_INFO si;
            GetSystemInfo(&si);
            decoders = std::clamp((int)si.dwNumberOfProcessors - 1, 1, 3);
        }
        for (int i = 0; i <= decoders; ++i)
            if (!Start(i ? DecodeThread : ExtractThread)) return false;
        return true;
    }

    // Opens a PDF or PSD held in memory, beginning at page 'start' (clamped).
    bool OpenEmbedded(const std::wstring& name, std::shared_ptr<std::vector<BYTE>> bytes,
                      SIZE view, SIZE monitor, long long start, int direction)
    {
        path = single = name;
        if (IsPdf(name.c_str())) {
            pdf = std::make_shared<PdfDocument>();
            if (!pdf->OpenMemory(std::move(bytes))) return false;
        } else if (IsPsd(name.c_str()) && GetPsd().ok) {
            psd = std::make_shared<PsdDocument>();
            psd->data = std::move(bytes);
        } else {
            return false;
        }
        SetBox(view);
        screen = monitor;
        slots.resize(pdf ? (size_t)pdf->pages : 1);
        want = (size_t)std::clamp(start, 0LL, (long long)slots.size() - 1);
        dir = direction;
        return Start(pdf ? RenderThread : PsdThread);
    }

    void Request(size_t page)
    {
        EnterCriticalSection(&cs);
        if (page != want) dir = page > want ? 1 : -1;
        want = page;
        for (size_t i = 0; i < slots.size(); ++i) {
            if (Near(i)) continue;
            Slot& s = slots[i];
            s.picture.reset();
            // Documents are never decoded here, so their bytes are released here.
            if (s.embedded && s.bytes && stored > (kCacheMB << 20)) {
                stored -= s.bytes->size();
                s.bytes.reset();
            }
        }
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
    }

    // Blocks until the requested page is decoded. Returns null if it failed.
    std::shared_ptr<Picture> Wait(size_t page)
    {
        EnterCriticalSection(&cs);
        while (!slots[page].picture && !slots[page].failed)
            SleepConditionVariableCS(&cv, &cs, INFINITE);
        std::shared_ptr<Picture> result = slots[page].picture;
        LeaveCriticalSection(&cs);
        return result;
    }

    // Blocks until an embedded document is extracted. Returns null if it failed.
    std::shared_ptr<std::vector<BYTE>> WaitBytes(size_t page)
    {
        EnterCriticalSection(&cs);
        while (!slots[page].bytes && !slots[page].failed)
            SleepConditionVariableCS(&cv, &cs, INFINITE);
        std::shared_ptr<std::vector<BYTE>> result = slots[page].bytes;
        LeaveCriticalSection(&cs);
        return result;
    }

    void Extract(size_t page);
    void ExtractLoop();
    void DecodeLoop();
    void RenderLoop();
    void PsdLoop();

    static DWORD WINAPI ExtractThread(void* p)
    {
        static_cast<Session*>(p)->ExtractLoop();
        return 0;
    }
    static DWORD WINAPI DecodeThread(void* p)
    {
        static_cast<Session*>(p)->DecodeLoop();
        return 0;
    }
    static DWORD WINAPI RenderThread(void* p)
    {
        static_cast<Session*>(p)->RenderLoop();
        return 0;
    }
    static DWORD WINAPI PsdThread(void* p)
    {
        static_cast<Session*>(p)->PsdLoop();
        return 0;
    }
};

struct Extractor : ComObject<IExtractCallback_> {
    Session* session;
    UINT32 target;
    size_t page;
    size_t limit;
    UINT64 expected;
    MemoryStream* out = nullptr;

    Extractor(Session* s, const Entry& e, size_t p)
        : session(s), target(e.index), page(p), limit(EntryLimit(e.name.c_str())),
          expected(e.size) {}
    ~Extractor() override { if (out) out->Release(); }
    bool Supports(REFIID iid) override
    {
        return iid == IID_ExtractCallback_ || iid == IID_Progress_;
    }
    STDMETHODIMP SetTotal(UINT64) override { return S_OK; }
    STDMETHODIMP SetCompleted(const UINT64*) override
    {
        EnterCriticalSection(&session->cs);
        const bool wanted = session->Near(page);
        LeaveCriticalSection(&session->cs);
        if (!wanted) session->aborted = true; // the user has moved on
        return session->stop || !wanted ? E_ABORT : S_OK;
    }
    STDMETHODIMP GetStream(UINT32 index, ISeqOutStream** stream, INT32 mode) override
    {
        *stream = nullptr;
        if (session->stop) return E_ABORT;
        if (mode == 0 && index == target && !out) {
            out = new MemoryStream;
            out->limit = limit;
            // Avoids repeated reallocation of large entries.
            try { out->data.reserve((size_t)std::min<UINT64>(expected, limit)); }
            catch (...) {}
            out->AddRef();
            *stream = out;
        }
        return S_OK;
    }
    STDMETHODIMP PrepareOperation(INT32) override { return S_OK; }
    STDMETHODIMP SetOperationResult(INT32 result) override
    {
        if (out && !session->aborted) session->Deliver(page, out->data, result == 0);
        if (out) out->Release();
        out = nullptr;
        return S_OK;
    }
};

void Session::Extract(size_t page)
{
    if (archive.pages.empty()) {
        std::vector<BYTE> data;
        long long total = ReadStart(path.c_str(), data, kMaxFileBytes);
        Deliver(page, data, total > 0 && total <= (long long)kMaxFileBytes);
        return;
    }
    UINT32 index = archive.pages[page].index;
    Extractor* callback = new Extractor(this, archive.pages[page], page);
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
            page = FirstInWindow([this](const Slot& s) {
                return !s.bytes && !s.picture && !s.failed &&
                       (!s.onDemand || &s == &slots[want]);
            });
            if (page < slots.size()) break;
            SleepConditionVariableCS(&cv, &cs, INFINITE);
        }
        LeaveCriticalSection(&cs);

        aborted = delivered = false;
        try { Extract(page); } catch (...) {} // marked as failed below

        EnterCriticalSection(&cs);
        if (!stop && !aborted && !delivered && Near(page)) slots[page].failed = true;
        LeaveCriticalSection(&cs);
        WakeAllConditionVariable(&cv);
    }
}

void Session::DecodeLoop()
{
    EnterCriticalSection(&cs);
    while (!stop) {
        size_t page = FirstInWindow([](const Slot& s) {
            return !s.embedded && s.bytes && !s.picture && !s.busy && !s.failed;
        });
        if (page == slots.size()) {
            SleepConditionVariableCS(&cv, &cs, INFINITE);
            continue;
        }
        slots[page].busy = true;
        std::shared_ptr<std::vector<BYTE>> bytes = slots[page].bytes;
        const SIZE view = box;
        LeaveCriticalSection(&cs);

        std::shared_ptr<Picture> picture;
        try {
            picture = std::make_shared<Picture>();
            if (Decode(bytes, *picture, screen, stop)) {
                CapToScreen(*picture, screen, stop);
                Shrink(*picture, view, stop);
            } else {
                picture.reset();
            }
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
        WakeAllConditionVariable(&cv);
    }
    LeaveCriticalSection(&cs);
}

// PDF pages are rendered large enough to cover the monitor, ready for zooming.
void Session::RenderLoop()
{
    EnterCriticalSection(&cs);
    while (!stop) {
        size_t page = FirstInWindow([](const Slot& s) {
            return !s.picture && !s.failed;
        });
        if (page == slots.size()) {
            SleepConditionVariableCS(&cv, &cs, INFINITE);
            continue;
        }
        const SIZE view = box;
        LeaveCriticalSection(&cs);

        std::shared_ptr<Picture> picture;
        try {
            picture = std::make_shared<Picture>();
            picture->source = pdf->PageSize((int)page, screen, false);
            const SIZE large = pdf->PageSize((int)page, screen, true, kMaxZoomPixels);
            if (pdf->Render((int)page, large, picture->full, stop))
                Shrink(*picture, view, stop);
            else
                picture.reset();
        } catch (...) {
            picture.reset();
        }

        EnterCriticalSection(&cs);
        if (!picture) slots[page].failed = true;
        else if (Near(page)) slots[page].picture = picture;
        WakeAllConditionVariable(&cv);
    }
    LeaveCriticalSection(&cs);
}

// Loads the PSD, then composites it again whenever layer visibility changes.
void Session::PsdLoop()
{
    bool loaded = false, first = true;
    std::vector<char> visible;
    try {
        loaded = psd->Load(path.c_str(), screen);
        if (loaded) visible = psd->Defaults();
    } catch (...) {
        loaded = false;
    }

    uint32_t done = 0;
    EnterCriticalSection(&cs);
    while (!stop) {
        if (!first && serial == done) {
            SleepConditionVariableCS(&cv, &cs, INFINITE);
            continue;
        }
        const uint32_t current = serial;
        const SIZE view = box;
        const HWND target = notify;
        if (!first) {
            try { visible = wanted; } catch (...) {} // copied while locked
        }
        LeaveCriticalSection(&cs);

        std::shared_ptr<Picture> picture;
        try {
            picture = std::make_shared<Picture>();
            if (loaded && psd->Render(visible, picture->full, stop)) {
                picture->source = { psd->width, psd->height };
                Shrink(*picture, view, stop);
            } else {
                picture.reset();
            }
        } catch (...) {
            picture.reset();
        }

        EnterCriticalSection(&cs);
        if (picture) slots[0].picture = picture;
        else if (first) slots[0].failed = true;
        done = current;
        first = false;
        WakeAllConditionVariable(&cv);
        if (picture && target) PostMessageW(target, kLayersReady, 0, 0);
    }
    LeaveCriticalSection(&cs);
}

// ================================================================ Viewer

// The image files of one folder, in name order.
struct Listing {
    std::wstring folder;
    ULONGLONG time = 0;
    std::vector<std::wstring> names;
};

// One line of the layers panel.
struct PanelRow {
    int layer; // -1 for the header
    int depth;
    bool group, open;
    bool shown; // the layer's own setting
    bool locked; // inside a hidden group, so it cannot be toggled
};

struct Viewer {
    std::shared_ptr<Session> session; // the current file
    std::shared_ptr<Session> inner; // the PDF or PSD open inside the current ZIP
    std::vector<std::shared_ptr<Session>> cache; // recent and preloaded images
    std::vector<std::shared_ptr<Session>> retired; // cancelled, threads finishing
    Listing listing;
    std::shared_ptr<Picture> shown;
    SIZE size = {}, told = {}; // current image size; last size sent to Opus
    size_t page = 0; // page of the file, or entry of the ZIP
    size_t sub = 0; // page of the PDF inside a ZIP
    int dir = 1; // browsing direction
    bool pending = false; // a step is posted but not yet handled
    std::wstring message;
    int wheel = 0;
    bool counter = false; // the page index is up
    bool layers = false; // the layers panel is up (mouse only)
    POINT last = {};
    HHOOK keys = nullptr; // keyboard interception

    size_t frame = 0; // current animation frame
    uint32_t played = 0; // completed animation loops
    ULONGLONG due = 0; // when the current frame should end

    RECT view = {}; // the fitted image, client coordinates
    bool zooming = false; // true while the button is held
    HWND zoom = nullptr; // fullscreen overlay, only while zooming
    int panX = 0, panY = 0; // zoomed image offset on the screen (never > 0)

    // Layers panel
    std::vector<char> visible, collapsed; // per PSD layer
    std::vector<PanelRow> rows; // as last painted
    bool panelOpen = true;
    RECT panel = {}; // empty while the panel is hidden
    int scroll = 0, rowHeight = 0, iconWidth = 0;
    int leading = 0; // blank space the font leaves above its text
    bool pressing = false, dragged = false; // left button went down on the panel
    POINT press = {};
    int pressScroll = 0;
};

// The session that produces the picture on screen.
static Session* Doc(const Viewer* v)
{
    return v->inner ? v->inner.get() : v->session.get();
}

// The pixels for zooming. Requires v->shown.
static const Image& Current(const Viewer* v)
{
    const Picture& pic = *v->shown;
    return v->frame && pic.anim ? pic.anim->canvas : pic.full;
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

// ================================================================ Drawing

// Recalculates the fitted image box, and rescales the copy if the size has changed.
static void LockView(HWND hwnd, Viewer* v)
{
    SetRectEmpty(&v->view);
    if (!v->shown) return;
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (IsRectEmpty(&rc)) return;

    Picture& pic = *v->shown;
    const SIZE box = { rc.right, rc.bottom };
    const SIZE s = FitSize(pic.source, box);
    const LONG x = (rc.right - s.cx) / 2, y = (rc.bottom - s.cy) / 2;
    v->view = { x, y, x + s.cx, y + s.cy };

    if (s.cx != pic.full.width && (s.cx != pic.fit.width || s.cy != pic.fit.height)) {
        const volatile bool never = false;
        try { Shrink(pic, box, never); } catch (...) { pic.fit = Image(); }
    }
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

// An image of the right size is copied 1:1, which is much faster than stretching.
// 'fast' trades scaling quality for speed during animation playback and zoom.
static void Draw(HDC dc, const Image& img, const RECT& dst, bool fast)
{
    BITMAPINFO bi = DibInfo(img.width, img.height);
    const int w = Width(dst), h = Height(dst);
    if (w == img.width && h == img.height) {
        SetDIBitsToDevice(dc, dst.left, dst.top, w, h, 0, 0, 0, h,
                          img.pixels.data(), &bi, DIB_RGB_COLORS);
        return;
    }
    SetStretchBltMode(dc, fast ? COLORONCOLOR : HALFTONE);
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

// The system message font, shared by the page counter and the layers panel.
static HFONT CreateUiFont()
{
    NONCLIENTMETRICSW metrics = {};
    metrics.cbSize = sizeof(metrics);
    if (!SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
        return nullptr;
    return CreateFontIndirectW(&metrics.lfMessageFont);
}

// Vertical extent of the visible glyphs, relative to the baseline (up is positive).
static bool InkBounds(HDC dc, const std::wstring& text, int& top, int& bottom)
{
    const MAT2 identity = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
    bool found = false;
    for (wchar_t c : text) {
        if (c == L' ') continue; // nothing visible
        GLYPHMETRICS gm = {};
        if (GetGlyphOutlineW(dc, c, GGO_METRICS, &gm, 0, nullptr, &identity) == GDI_ERROR)
            return false; // not an outline font
        const int high = (int)gm.gmptGlyphOrigin.y;
        const int low = high - (int)gm.gmBlackBoxY;
        top = found ? std::max(top, high) : high;
        bottom = found ? std::min(bottom, low) : low;
        found = true;
    }
    return found;
}

// Shows error messages for any file, and the page number for ZIP and PDF files.
// The background wraps the text.
static void DrawCounter(HDC dc, const RECT& rc, Viewer* v)
{
    std::wstring text = v->message;
    const bool number = text.empty();
    if (number && v->counter && v->session && v->session->Paged()) {
        text = std::to_wstring(v->page + 1) + L" / " +
               std::to_wstring(v->session->slots.size());
        if (v->inner && v->inner->pdf) // the page within a PDF inside a ZIP
            text += L"  (" + std::to_wstring(v->sub + 1) + L" / " +
                    std::to_wstring(v->inner->slots.size()) + L")";
    }
    if (text.empty()) return;

    const int saved = SaveDC(dc);
    HFONT font = CreateUiFont();
    SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));

    TEXTMETRICW tm = {};
    GetTextMetricsW(dc, &tm);
    SIZE extent = {};
    GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &extent);

    // By default the line, without the font's blank top margin.
    int top = tm.tmAscent - std::max(0L, tm.tmInternalLeading);
    int bottom = -tm.tmDescent;
    int high = 0, low = 0;
    if (number && InkBounds(dc, text, high, low)) { // exactly the visible glyphs
        top = high;
        bottom = low;
    }

    // Centered, flush with the visible bottom edge, and never larger than that area.
    const int w = std::min((int)extent.cx, Width(rc));
    const int h = std::min(top - bottom, Height(rc));
    RECT box;
    box.left = rc.left + (Width(rc) - w) / 2;
    box.right = box.left + w;
    box.bottom = rc.bottom;
    box.top = box.bottom - h;

    ShadeRect(dc, box);

    IntersectClipRect(dc, box.left, box.top, box.right, box.bottom);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    const int baseline = box.bottom + bottom;
    if (extent.cx <= w) {
        SetTextAlign(dc, TA_LEFT | TA_BASELINE);
        TextOutW(dc, box.left, baseline, text.c_str(), (int)text.size());
    } else { // too long for the window: shorten with an ellipsis
        RECT line = { box.left, baseline - tm.tmAscent, box.right, baseline + tm.tmDescent };
        DrawTextW(dc, text.c_str(), -1, &line, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    RestoreDC(dc, saved);
    if (font) DeleteObject(font);
}

// ================================================================ Layers panel

// Lists the layers of a group, topmost first.
static void AddRows(Viewer* v, const PsdDocument& psd, int parent, int depth, bool locked)
{
    const std::vector<int>& list = psd.children[(size_t)(parent + 1)];
    for (auto it = list.rbegin(); it != list.rend(); ++it) {
        const int i = *it;
        const bool group = psd.layers[i].Group();
        const bool open = group && !v->collapsed[i];
        const bool visible = v->visible[i] != 0;
        v->rows.push_back({ i, depth, group, open, visible, locked });
        if (open) AddRows(v, psd, i, depth + 1, locked || !visible);
    }
}

// Flush with the top right corner, exactly as large as its rows, and growing to
// the left to fit the longest name. Shown by the mouse only.
static void DrawPanel(HWND hwnd, HDC dc, const RECT& client, Viewer* v)
{
    v->rows.clear();
    SetRectEmpty(&v->panel);
    if (!v->layers || !v->shown || !v->session || !Doc(v)->psd || v->visible.empty())
        return;
    const PsdDocument& psd = *Doc(v)->psd;
    v->rows.push_back({ -1, 0, true, v->panelOpen, true, false });
    if (v->panelOpen) AddRows(v, psd, -1, 0, false);

    const int saved = SaveDC(dc);
    HFONT font = CreateUiFont();
    SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
    TEXTMETRICW tm = {};
    GetTextMetricsW(dc, &tm);
    v->rowHeight = std::max(1L, tm.tmHeight);
    v->leading = std::max(0L, tm.tmInternalLeading);
    v->iconWidth = tm.tmHeight;

    auto label = [&](const PanelRow& row) -> const wchar_t* {
        if (row.layer < 0) return L"Layers";
        const std::wstring& name = psd.layers[row.layer].name;
        return name.empty() ? L"(unnamed)" : name.c_str(); // no blank rows
    };
    int width = 0;
    for (const PanelRow& row : v->rows) {
        SIZE text = {};
        const wchar_t* s = label(row);
        GetTextExtentPoint32W(dc, s, lstrlenW(s), &text);
        width = std::max(width, (row.depth + 1) * v->iconWidth + (int)text.cx);
    }
    width = std::min(width, Width(client));

    // The first row is raised by the font's blank top margin.
    const int content = (int)v->rows.size() * v->rowHeight - v->leading;
    const int height = std::min(content, (int)VisibleBottom(hwnd, client));
    v->scroll = std::clamp(v->scroll, 0, std::max(0, content - height));
    v->panel = { client.right - width, client.top, client.right, client.top + height };

    ShadeRect(dc, v->panel);
    IntersectClipRect(dc, v->panel.left, v->panel.top, v->panel.right, v->panel.bottom);
    SetBkMode(dc, TRANSPARENT);
    const UINT format = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
    for (size_t n = 0; n < v->rows.size(); ++n) {
        const PanelRow& row = v->rows[n];
        const int top = v->panel.top + (int)n * v->rowHeight - v->leading - v->scroll;
        if (top + v->rowHeight <= v->panel.top || top >= v->panel.bottom) continue;
        const int left = v->panel.left + row.depth * v->iconWidth;
        SetTextColor(dc, row.shown ? RGB(255, 255, 255) : RGB(135, 135, 135));
        if (row.group) {
            RECT icon = { left, top, left + v->iconWidth, top + v->rowHeight };
            DrawTextW(dc, row.open ? L"-" : L"+", -1, &icon, format | DT_CENTER);
        }
        RECT text = { left + v->iconWidth, top, v->panel.right, top + v->rowHeight };
        DrawTextW(dc, label(row), -1, &text, format | DT_END_ELLIPSIS);
    }

    RestoreDC(dc, saved);
    if (font) DeleteObject(font);
}

// True while the panel is being dragged or the cursor rests inside it.
static bool PanelInUse(HWND hwnd, const Viewer* v)
{
    if (v->pressing) return true;
    POINT p;
    if (v->zooming || !GetCursorPos(&p) || WindowFromPoint(p) != hwnd) return false;
    ScreenToClient(hwnd, &p);
    return PtInRect(&v->panel, p) != FALSE;
}

// A click on the panel: + and - expand or collapse, a name shows or hides its layer.
static void ClickPanel(HWND hwnd, Viewer* v, POINT p)
{
    if (!v->session || !Doc(v)->psd || v->rowHeight <= 0) return;
    const int index = (p.y - v->panel.top + v->scroll + v->leading) / v->rowHeight;
    if (index < 0 || index >= (int)v->rows.size()) return;
    const PanelRow row = v->rows[index];

    if (row.layer < 0) {
        v->panelOpen = !v->panelOpen;
        v->scroll = 0;
    } else if (row.group && p.x < v->panel.left + (row.depth + 1) * v->iconWidth) {
        v->collapsed[row.layer] = !v->collapsed[row.layer];
    } else if (!row.locked) {
        v->visible[row.layer] = !v->visible[row.layer];
        Doc(v)->SetVisibility(hwnd, v->visible);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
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
            const Picture& pic = *v->shown;
            // The pre-scaled copy holds frame 0 only, so animations never have one.
            const Image& img = v->frame && pic.anim ? pic.anim->canvas
                             : !pic.fit.pixels.empty() ? pic.fit : pic.full;
            Draw(dc, img, v->view, pic.Animated());
        }
        DrawPanel(hwnd, dc, rc, v);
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
// Large images were capped to this size already and are copied 1:1.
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
        Draw(dc, img, dst, true);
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

    const Image& img = Current(v);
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

    RECT screen = Monitor(hwnd).rcMonitor;
    v->zoom = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                              kZoomClass, L"", WS_POPUP,
                              screen.left, screen.top, Width(screen), Height(screen),
                              root, nullptr, g_module, hwnd);
    if (!v->zoom) return;

    v->zooming = true;
    SetCapture(hwnd);
    ShowWindow(v->zoom, SW_SHOWNOACTIVATE);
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

    // A cached animation may have been played before, so rewind its decoder.
    AnimPlayer* anim = v->shown->anim.get();
    if (anim->next != 1 && (!anim->Rewind() || !anim->Step(v->session->stop))) return;
    v->due = GetTickCount64();
    ScheduleFrame(hwnd, v, anim->delay);
}

static void NextFrame(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    if (!v->shown || !v->shown->Animated() || !v->session) return;

    Picture& pic = *v->shown;
    size_t next = v->frame + 1;
    if (next >= pic.anim->count) {
        if (pic.loops && ++v->played >= pic.loops) return; // stay on the last frame
        next = 0;
    }
    if (next == 0 && !pic.anim->Rewind()) return;
    if (!pic.anim->Step(v->session->stop)) return;

    v->frame = next;
    ScheduleFrame(hwnd, v, pic.anim->delay);
    InvalidateRect(hwnd, nullptr, FALSE);
    if (v->zoom) {
        InvalidateRect(v->zoom, nullptr, FALSE);
        UpdateWindow(v->zoom);
    }
}

// ================================================================ Input gate

// Kept per thread rather than per viewer, so it survives a new viewer window.
struct InputGate {
    DWORD ready = 0; // when the current image appeared
    DWORD turnStart = 0; // when the next file was requested from Opus
    int turning = 0; // direction of that request: -1, +1, or 0 for none
};
static thread_local InputGate t_gate;

static void MarkReady() { t_gate.ready = GetTickCount(); }

// True for input that was generated before the current image appeared.
static bool OlderThanImage(DWORD time) { return (LONG)(time - t_gate.ready) < 0; }

// True while Opus has not yet loaded the file requested in this direction.
static bool Turning(int dir)
{
    return t_gate.turning == dir && GetTickCount() - t_gate.turnStart < kTurnTimeoutMs;
}

static bool IsBackKey(WPARAM key)
{
    return key == VK_LEFT || key == VK_UP || key == VK_PRIOR || key == VK_BACK;
}

static bool IsStepKey(WPARAM key)
{
    return IsBackKey(key) || key == VK_RIGHT || key == VK_DOWN || key == VK_NEXT;
}

// True if a step key must be ignored. Auto-repeats count only while the key is
// really held down, and only if they are newer than the image on screen.
static bool StaleKey(WPARAM key, LPARAM flags, DWORD time)
{
    if (Turning(IsBackKey(key) ? -1 : 1)) return true;
    if (!(flags & (1L << 30))) return false; // a fresh press
    return !(GetAsyncKeyState((int)key) & 0x8000) || OlderThanImage(time);
}

// ================================================================ Pages

// Shows the page index, or keeps it up. Repaints only when it was hidden.
static void ShowCounter(HWND hwnd, Viewer* v)
{
    SetTimer(hwnd, kCounterTimer, kCounterMs, nullptr);
    if (!v->counter) {
        v->counter = true;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

// For mouse input: shows the layers panel as well as the page index.
static void ShowPanel(HWND hwnd, Viewer* v)
{
    if (!v->layers) {
        v->layers = true;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    ShowCounter(hwnd, v);
}

// Tells Opus the image size changed, so it can resize the viewer window.
static void NotifySize(HWND hwnd, Viewer* v)
{
    if (v->size.cx == v->told.cx && v->size.cy == v->told.cy) return;
    v->told = v->size;
    DVPNMSIZECHANGE nm = {};
    nm.hdr.hwndFrom = hwnd;
    nm.hdr.idFrom = static_cast<UINT_PTR>(GetDlgCtrlID(hwnd));
    nm.hdr.code = static_cast<UINT>(DVPN_SIZECHANGE);
    nm.szSize = v->size;
    SendMessageW(GetParent(hwnd), WM_NOTIFY, nm.hdr.idFrom, reinterpret_cast<LPARAM>(&nm));
}

// Paints the picture before returning.
static void Display(HWND hwnd, Viewer* v, std::shared_ptr<Picture> picture)
{
    // Drop everything that belonged to the previous image before switching.
    SetRectEmpty(&v->view);
    v->panX = v->panY = 0;

    v->shown = picture;
    v->size = picture->source;
    v->message.clear();
    StartAnimation(hwnd, v);
    LockView(hwnd, v);
    NotifySize(hwnd, v); // before painting; a resize arrives as WM_SIZE
    UpdateZoom(v, true);
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
    GdiFlush();
}

// Replaces the picture with an error message.
static void ShowFailure(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    v->shown.reset();
    v->frame = 0;
    v->size = {};
    SetRectEmpty(&v->view);
    v->message = L"Cannot display " + v->session->Name(v->page);
    if (Doc(v)->pdf)
        v->message += L" (page " +
                      std::to_wstring((v->inner ? v->sub : v->page) + 1) + L")";
    EndZoom(hwnd, v);
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
}

static void Retire(Viewer* v, std::shared_ptr<Session> s)
{
    s->Cancel();
    v->retired.push_back(std::move(s));
}

// Frees cancelled sessions without blocking.
static void Reap(Viewer* v)
{
    auto& r = v->retired;
    r.erase(std::remove_if(r.begin(), r.end(),
                           [](const std::shared_ptr<Session>& s) { return s->Done(); }),
            r.end());
}

// Forgets everything about the layers of the previous document.
static void ResetPanel(HWND hwnd, Viewer* v)
{
    const bool captured = v->pressing;
    v->pressing = v->dragged = false;
    if (captured && GetCapture() == hwnd) ReleaseCapture();
    v->visible.clear();
    v->collapsed.clear();
    v->rows.clear();
    SetRectEmpty(&v->panel);
    v->scroll = 0;
}

// Closes the document that was opened from inside a ZIP.
static void DropInner(HWND hwnd, Viewer* v)
{
    ResetPanel(hwnd, v);
    if (v->inner) {
        Retire(v, v->inner);
        v->inner.reset();
    }
    v->sub = 0;
}

// The layer list is complete once a picture exists.
static void SetupLayers(Viewer* v)
{
    const std::shared_ptr<PsdDocument> psd = Doc(v)->psd;
    if (!psd) return;
    v->visible = psd->Defaults();
    v->collapsed.clear();
    for (const PsdLayer& layer : psd->layers)
        v->collapsed.push_back(layer.info.type == 2);
}

// Gets the picture for entry v->page, which has already been requested.
// An embedded PDF or PSD is opened from memory, at page 'start' (clamped).
static std::shared_ptr<Picture> OpenEntry(HWND hwnd, Viewer* v, long long start,
                                          int direction)
{
    DropInner(hwnd, v);
    Session& outer = *v->session;
    if (!outer.slots[v->page].embedded) {
        std::shared_ptr<Picture> picture = outer.Wait(v->page);
        if (picture) SetupLayers(v); // standalone PSD
        return picture;
    }

    std::shared_ptr<std::vector<BYTE>> bytes = outer.WaitBytes(v->page);
    if (!bytes) return nullptr;
    auto doc = std::make_shared<Session>();
    const RECT m = Monitor(hwnd).rcMonitor;
    if (!doc->OpenEmbedded(outer.Name(v->page), bytes, Box(hwnd),
                           { Width(m), Height(m) }, start, direction))
        return nullptr;

    // Kept even if this page fails, so the other pages can still be reached.
    v->inner = doc;
    v->sub = doc->want;
    std::shared_ptr<Picture> picture = doc->Wait(v->sub);
    if (picture) SetupLayers(v);
    return picture;
}

// 'page' is the page of the file or the ZIP entry; 'sub' is the page of an
// embedded PDF. Both are clamped.
static void ShowPage(HWND hwnd, Viewer* v, long long page, long long sub)
{
    page = std::clamp(page, 0LL, (long long)v->session->slots.size() - 1);
    std::shared_ptr<Picture> picture;

    if (page == (long long)v->page) {
        if (!v->inner || !v->inner->pdf) return;
        sub = std::clamp(sub, 0LL, (long long)v->inner->slots.size() - 1);
        if (sub == (long long)v->sub) return;
        v->sub = (size_t)sub;
        v->inner->Request(v->sub);
        picture = v->inner->Wait(v->sub);
    } else {
        const int direction = page > (long long)v->page ? 1 : -1;
        v->page = (size_t)page;
        v->session->Request(v->page);
        picture = OpenEntry(hwnd, v, sub, direction);
        Reap(v);
    }

    if (picture) Display(hwnd, v, picture);
    else ShowFailure(hwnd, v);
}

// Posted, so that nothing heavy runs inside the keyboard hook.
// Only one step can be waiting at a time, so steps never pile up.
static void StepPage(HWND hwnd, Viewer* v, int direction, bool jump = false)
{
    if (!v->session || v->pending) return;
    v->dir = direction;
    v->pending = PostMessageW(hwnd, kStep, jump, direction) != FALSE;
}

// Scrolls the layers panel if the cursor is over it.
static bool ScrollPanel(HWND hwnd, Viewer* v, WPARAM wp)
{
    if (v->zooming || IsRectEmpty(&v->panel)) return false;
    POINT p;
    GetCursorPos(&p);
    ScreenToClient(hwnd, &p);
    if (!PtInRect(&v->panel, p)) return false;
    v->scroll -= GET_WHEEL_DELTA_WPARAM(wp) * v->rowHeight * 3 / WHEEL_DELTA;
    InvalidateRect(hwnd, nullptr, FALSE); // painting clamps the offset
    return true;
}

// Returns false only when nothing is open, so Opus can handle the wheel.
// One event moves at most one page, so every page is displayed.
static bool HandleWheel(HWND hwnd, Viewer* v, WPARAM wp)
{
    if (v->session) ShowPanel(hwnd, v);
    if (ScrollPanel(hwnd, v, wp)) return true;
    const int delta = GET_WHEEL_DELTA_WPARAM(wp);
    if (Turning(delta > 0 ? -1 : 1) || OlderThanImage((DWORD)GetMessageTime())) {
        v->wheel = 0; // swallow it
        return true;
    }
    if (!v->session) return false;
    v->wheel += delta;
    const int notches = v->wheel / WHEEL_DELTA;
    v->wheel %= WHEEL_DELTA;
    if (notches) StepPage(hwnd, v, notches > 0 ? -1 : 1);
    return true;
}

// False leaves the key (Space included) to Opus / QuickShow.
static bool HandleKey(HWND hwnd, Viewer* v, WPARAM key, LPARAM flags, DWORD time)
{
    if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0) return false;
    // Swallowed even with no file open, so Opus cannot act on a stale repeat.
    if (IsStepKey(key) && StaleKey(key, flags, time)) return true;
    if (!v->session) return false;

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
        // Jumps stay inside the current archive or PDF.
        const bool home = key == VK_HOME;
        const size_t entry = home ? 0 : v->session->slots.size() - 1;
        bool there = v->page == entry;
        if (there && v->inner && v->inner->pdf)
            there = v->sub == (home ? 0 : v->inner->slots.size() - 1);
        if (there) return v->zooming;
        StepPage(hwnd, v, home ? -1 : 1, true);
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

    HWND root = GetAncestor(target, GA_ROOT);
    GetClassNameW(root, cls, 64);
    if (lstrcmpiW(cls, L"dopus.viewpicframe") != 0) return nullptr;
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
            if (m->wParam != VK_SPACE &&
                HandleKey(viewer, v, m->wParam, m->lParam, m->time))
                m->message = WM_NULL; // consumed
        } else if (IsStepKey(m->wParam) && (m->lParam & (1L << 30)) &&
                   StaleKey(m->wParam, m->lParam, m->time)) {
            m->message = WM_NULL; // stale repeat aimed at the Opus file list
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// ================================================================ Loading

// Returns a cached session, or starts a new one.
static std::shared_ptr<Session> Acquire(HWND hwnd, Viewer* v, const wchar_t* path)
{
    const Stamp stamp = FileStamp(path);
    for (size_t i = 0; i < v->cache.size(); ++i) {
        std::shared_ptr<Session> s = v->cache[i];
        if (lstrcmpiW(s->path.c_str(), path) != 0) continue;
        v->cache.erase(v->cache.begin() + i);
        if (s->stamp.time == stamp.time && s->stamp.size == stamp.size) {
            v->cache.push_back(s); // most recently used
            return s;
        }
        Retire(v, s); // the file has changed
        break;
    }
    auto s = std::make_shared<Session>();
    RECT m = Monitor(hwnd).rcMonitor;
    if (!s->Open(path, Box(hwnd), { Width(m), Height(m) })) return nullptr;
    if (!IsDocument(path)) {
        v->cache.push_back(s);
        while (v->cache.size() > kKeepFiles) {
            Retire(v, v->cache.front());
            v->cache.erase(v->cache.begin());
        }
    }
    return s;
}

// Reads the folder only when it is new or has changed.
static void RefreshListing(Listing& list, const std::wstring& folder)
{
    const ULONGLONG time = FileStamp(folder.c_str()).time;
    if (list.folder == folder && list.time == time) return;
    list.folder = folder;
    list.time = time;
    list.names.clear();

    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW((folder + L"*").c_str(), FindExInfoBasic, &fd,
                                   FindExSearchNameMatch, nullptr,
                                   FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            IsSupportedImage(fd.cFileName))
            list.names.push_back(fd.cFileName);
    } while (FindNextFileW(find, &fd));
    FindClose(find);

    std::sort(list.names.begin(), list.names.end(),
              [](const std::wstring& a, const std::wstring& b) {
                  return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
              });
}

// Preloads two files ahead and one behind, in name order.
static void Prefetch(HWND hwnd, Viewer* v)
{
    if (!v->session || IsDocument(v->session->path.c_str())) return;
    const std::wstring path = v->session->path;
    const size_t cut = path.find_last_of(L"\\/") + 1;
    const std::wstring folder = path.substr(0, cut), name = path.substr(cut);

    RefreshListing(v->listing, folder);
    const auto& names = v->listing.names;
    const auto found = std::find_if(names.begin(), names.end(), [&](const std::wstring& n) {
        return lstrcmpiW(n.c_str(), name.c_str()) == 0;
    });
    if (found == names.end()) return;

    const long long here = found - names.begin();
    std::vector<std::wstring> wanted = { path };
    for (int step : { -1, 2, 1 }) { // the nearest one ahead becomes most recent
        const long long i = here + (long long)step * v->dir;
        if (i >= 0 && i < (long long)names.size())
            wanted.push_back(folder + names[(size_t)i]);
    }

    // Stop unfinished preloads that are no longer useful.
    for (size_t i = v->cache.size(); i-- > 0;) {
        const bool keep = std::any_of(wanted.begin(), wanted.end(), [&](const auto& w) {
            return lstrcmpiW(w.c_str(), v->cache[i]->path.c_str()) == 0;
        });
        if (keep || v->cache[i]->Ready()) continue;
        Retire(v, v->cache[i]);
        v->cache.erase(v->cache.begin() + i);
    }
    for (size_t i = 1; i < wanted.size(); ++i) Acquire(hwnd, v, wanted[i].c_str());
}

// Detaches the current file. A standalone image stays cached.
static void Unload(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    EndZoom(hwnd, v);
    DropInner(hwnd, v);
    if (v->session) {
        if (IsDocument(v->session->path.c_str())) Retire(v, v->session);
        v->session.reset();
    }
    v->page = v->frame = 0;
    v->played = 0;
    v->wheel = 0;
    v->message.clear();
    v->size = v->told = {};
}

static void Clear(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kCounterTimer);
    Unload(hwnd, v);
    v->shown.reset();
    SetRectEmpty(&v->view);
    v->counter = v->layers = false;
}

// Returns once the image is on screen.
static BOOL Load(HWND hwnd, Viewer* v, const wchar_t* path)
{
    // True if this file was reached by going past the previous or next end.
    const bool turned = Turning(-1) || Turning(1);

    // On every way out: the requested file has arrived, and older input is stale.
    struct Finished {
        ~Finished()
        {
            t_gate.turning = 0;
            MarkReady();
        }
    } finished;

    Unload(hwnd, v);
    Reap(v);
    if (!path) {
        Clear(hwnd, v);
        return FALSE;
    }
    try {
        v->session = Acquire(hwnd, v, path);
        if (!v->session) {
            Clear(hwnd, v);
            return FALSE;
        }
        v->session->SetBox(Box(hwnd));
        v->session->Request(0);
        std::shared_ptr<Picture> picture = OpenEntry(hwnd, v, 0, 1);
        // A ZIP with more to show stays open when its first page fails.
        const bool browsable = IsZip(path) &&
            (v->session->slots.size() > 1 || (v->inner && v->inner->slots.size() > 1));
        if (!picture && !browsable) {
            Clear(hwnd, v);
            return FALSE;
        }
        if (turned) v->counter = true; // painted together with the first page
        if (picture) Display(hwnd, v, picture);
        else ShowFailure(hwnd, v);
        if (turned) ShowCounter(hwnd, v);
    } catch (...) {
        Clear(hwnd, v);
        return FALSE;
    }
    PostMessageW(hwnd, kPrefetch, 0, 0);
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
        return 0;

    case DVPLUGINMSG_LOADW:
        return Load(hwnd, v, reinterpret_cast<const wchar_t*>(lp));

    case kStep: {
        v->pending = false;
        if (!v->session) return 0;
        const int dir = lp < 0 ? -1 : 1;
        const size_t count = v->session->slots.size();
        long long page = (long long)v->page, sub = (long long)v->sub;

        if (wp) { // Home or End
            page = dir < 0 ? 0 : (long long)count - 1;
            sub = dir < 0 ? 0 : kLastPage;
        } else if (v->inner && v->inner->pdf &&
                   (dir < 0 ? v->sub > 0 : v->sub + 1 < v->inner->slots.size())) {
            sub += dir; // within an embedded PDF
        } else if (dir < 0 ? v->page == 0 : v->page + 1 >= count) {
            // Past either end: ask Opus for the neighbouring file, once.
            if (Turning(dir)) return 0;
            t_gate.turning = dir;
            t_gate.turnStart = GetTickCount();
            v->wheel = 0;
            // Opus may load the file or destroy this window during the call,
            // so v must not be used afterwards.
            const UINT_PTR action = dir < 0 ? DVIEWERACTION_PREV : DVIEWERACTION_NEXT;
            NMHDR nmh = { hwnd, action, static_cast<UINT>(DVPN_BUTTONACTION) };
            SendMessageW(GetParent(hwnd), WM_NOTIFY, nmh.idFrom,
                         reinterpret_cast<LPARAM>(&nmh));
            return 0;
        } else {
            page += dir;
            sub = dir < 0 ? kLastPage : 0;
        }
        ShowCounter(hwnd, v); // first, so the new page is painted with its index
        try { ShowPage(hwnd, v, page, sub); } catch (...) {}
        InvalidateRect(hwnd, nullptr, FALSE); // the inner page count may be new
        ShowCounter(hwnd, v); // the 100 ms starts once the page is on screen
        MarkReady();
        return 0;
    }

    case kPrefetch:
        try { Prefetch(hwnd, v); } catch (...) {}
        Reap(v);
        return 0;

    case kLayersReady: {
        if (!v->session || !Doc(v)->psd) return 0;
        std::shared_ptr<Picture> picture = Doc(v)->Latest();
        if (picture && picture != v->shown) {
            v->shown = picture;
            LockView(hwnd, v);
            UpdateZoom(v, true);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case DVPLUGINMSG_GETIMAGEINFOW: {
        VIEWERPLUGINFILEINFOW* info = reinterpret_cast<VIEWERPLUGINFILEINFOW*>(lp);
        if (!info || !v->size.cx) return FALSE;
        info->dwFlags |= DVPFIF_CanReturnViewer;
        info->wMajorType = DVPMajorType_Image;
        info->wMinorType = 0;
        info->szImageSize = v->size;
        info->iNumBits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETPICSIZE:
    case DVPLUGINMSG_GETORIGINALPICSIZE:
    case DVPLUGINMSG_GETEFFECTIVEPICSIZE: {
        if (!v->size.cx) return FALSE;
        SIZE* size = reinterpret_cast<SIZE*>(lp);
        int* bits = reinterpret_cast<int*>(wp);
        if (size) *size = v->size;
        if (bits) *bits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETCAPABILITIES:
        return VPCAPABILITY_WANTFOCUS | VPCAPABILITY_WANTMOUSEWHEEL |
               VPCAPABILITY_HASACCELERATORS;

    case DVPLUGINMSG_TRANSLATEACCEL: {
        MSG* m = reinterpret_cast<MSG*>(lp);
        if (!m || m->message != WM_KEYDOWN) return FALSE;
        return HandleKey(hwnd, v, m->wParam, m->lParam, m->time);
    }

    case DVPLUGINMSG_CLEAR:
    case DVPLUGINMSG_CLEARFORDELETE:
        Clear(hwnd, v);
        if (msg == DVPLUGINMSG_CLEARFORDELETE) { // release every file
            v->cache.clear();
            v->retired.clear();
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return TRUE;

    case DVPLUGINMSG_MOUSEWHEEL:
        return HandleWheel(hwnd, v, wp) ? TRUE : FALSE;

    case WM_MOUSEWHEEL:
        if (HandleWheel(hwnd, v, wp)) return 0;
        break;

    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        GetCursorPos(&v->last);
        const POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (PtInRect(&v->panel, p)) { // a click or the start of a drag
            v->pressing = true;
            v->dragged = false;
            v->press = p;
            v->pressScroll = v->scroll;
            SetCapture(hwnd);
        } else {
            BeginZoom(hwnd, v);
        }
        return 0;
    }

    case WM_LBUTTONUP:
        if (v->pressing) {
            const bool click = !v->dragged;
            v->pressing = false; // before ReleaseCapture, which sends a message
            ReleaseCapture();
            if (click) ClickPanel(hwnd, v, v->press);
            return 0;
        }
        EndZoom(hwnd, v);
        UpdateWindow(hwnd);
        return 0;

    case WM_CAPTURECHANGED:
        v->pressing = false;
        if (v->zooming) EndZoom(hwnd, v);
        return 0;

    case WM_MOUSEMOVE: {
        if (v->pressing) {
            const int moved = GET_Y_LPARAM(lp) - v->press.y;
            if (abs(moved) > GetSystemMetrics(SM_CYDRAG)) v->dragged = true;
            if (v->dragged) {
                v->scroll = v->pressScroll - moved;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
            }
            return 0;
        }
        POINT now;
        GetCursorPos(&now);
        if (now.x == v->last.x && now.y == v->last.y) return 0;
        v->last = now;
        if (v->zooming) {
            UpdateZoom(v);
        } else {
            ShowPanel(hwnd, v);
            UpdateWindow(hwnd); // the panel must exist before the next click
        }
        return 0;
    }

    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;

    case WM_KEYDOWN:
        if (HandleKey(hwnd, v, wp, lp, (DWORD)GetMessageTime())) return 0;
        break;

    case WM_TIMER:
        if (wp == kCounterTimer) {
            // While the panel is in use, the timer runs on and checks again.
            if (PanelInUse(hwnd, v)) return 0;
            KillTimer(hwnd, kCounterTimer);
            v->counter = v->layers = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == kAnimTimer) {
            NextFrame(hwnd, v);
        }
        return 0;

    case DVPLUGINMSG_RESIZE:
    case DVPLUGINMSG_REDRAW:
    case WM_SIZE:
        // Pre-scale later pages and files for the new size.
        if (v->session) v->session->SetBox(Box(hwnd));
        if (v->inner) v->inner->SetBox(Box(hwnd));
        for (const auto& s : v->cache) s->SetBox(Box(hwnd));
        LockView(hwnd, v);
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
        Clear(hwnd, v);
        v->cache.clear();
        v->retired.clear(); // waits for the threads before the DLL can unload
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
         L".zip;.pdf;.psd;.psb;.jpg;.jpeg;.jpe;.jfif;.png;.webp;.jxl;.gif");
    Copy(info->lpszName, info->cchNameMax, L"Viewer");
    info->uiMajorFileType = DVPMajorType_Image;
    info->idPlugin = kPluginGuid;
    return TRUE;
}

PLUGIN_EXPORT BOOL DVP_IdentifyFileW(HWND hwnd, LPWSTR name, LPVIEWERPLUGINFILEINFOW info,
                                     HANDLE)
{
    if (!name || !info) return FALSE;
    SIZE size = {};
    try {
        if (IsZip(name)) {
            Archive archive;
            if (!archive.Open(name)) return FALSE;
            RECT m = Monitor(hwnd).rcMonitor;
            if (!ProbeDimensions(archive, { Width(m), Height(m) }, size)) size = {};
        } else if (IsPdf(name)) {
            PdfDocument pdf;
            if (!pdf.Open(name)) return FALSE;
            RECT m = Monitor(hwnd).rcMonitor;
            size = pdf.PageSize(0, { Width(m), Height(m) }, false);
        } else if (IsPsd(name)) {
            std::vector<BYTE> header;
            const long long total = ReadStart(name, header, 64);
            if (!GetPsd().ok || total <= 0 || total > (long long)kMaxPsdBytes ||
                !ProbeData(header, size))
                return FALSE;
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
