// Bagel - a small, fast music player for Windows.
// Pure Win32 + Media Foundation (Windows' built-in decoders). No frameworks.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0A00   // Windows 10+
#define WINVER 0x0A00
#include <windows.h>
#undef GetCurrentTime   // winbase.h macro clashes with IMFMediaEngine::GetCurrentTime
#include <windowsx.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <audiosessiontypes.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <propsys.h>
#include <propvarutil.h>
#include <winhttp.h>
#include <initguid.h>   // instantiate the PKEY_* constants below in this file
#include <propkey.h>

#include <vector>
#include <string>
#include <string_view>
#include <algorithm>
#include <atomic>
#include <stdint.h>
// GDI+ (a system DLL) for the anti-aliased, rounded transport and speaker icons. Its headers expect
// min/max, which NOMINMAX hides.
namespace Gdiplus { using std::min; using std::max; }
#include <gdiplus.h>
#include <stdio.h>
#include <math.h>

// ---- keeping libc++'s prebuilt library code out (about half the exe) ----
// COFF linkers only drop unused COMDAT sections, so a prebuilt libc++ object that gets linked keeps
// every mingw object it names, whole: string.cpp.obj alone kept ~45 KB of printf/strtod, and anything
// that can throw (string, operator new, unordered_map's hash.cpp, thread-safe statics' cxa_guard)
// links libc++abi's exception/unwind support. So nothing here may link those objects:
// - std::string / std::wstring are instantiated in this file (built with -fno-exceptions, where an
//   impossible length error aborts) instead of linking string.cpp.obj; numbers go through Num, not
//   std::to_wstring (also string.cpp.obj).
// - operator new/delete and libc++'s abort hook are replaced (both are standard replacement points).
// - no unordered_map (hash.cpp throws): HashIndex below.
// - build.ps1 passes -fno-threadsafe-statics: no function-local static with a dynamic initializer may
//   be first reached from two threads at once. There are none; put such state at file scope instead.
// build.ps1 fails the build if any libc++ library object still gets linked (its "size guard").
template class std::basic_string<wchar_t>;
template class std::basic_string<char>;
namespace std { inline namespace __1 {
[[noreturn]] void __libcpp_verbose_abort(const char*, ...) noexcept { abort(); }
} }
void* operator new(size_t n) {
    void* p = malloc(n ? n : 1);
    if (!p) abort();   // out of memory: the library version would throw bad_alloc and end up here too
    return p;
}
void* operator new[](size_t n) { return operator new(n); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return malloc(n ? n : 1); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return malloc(n ? n : 1); }
void operator delete(void* p) noexcept { free(p); }
void operator delete[](void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }
void operator delete[](void* p, size_t) noexcept { free(p); }
// If something does link libc++abi again, this keeps its ~130 KB demangler (used only for an abort
// message nobody sees in a GUI app) out.
extern "C" char* __cxa_demangle(const char*, char*, size_t*, int* status) {
    if (status) *status = -2;
    return nullptr;
}
static std::wstring Num(long long v) {   // std::to_wstring would link string.cpp.obj (see above)
    wchar_t b[24];
    swprintf(b, 24, L"%lld", v);
    return b;
}

// ---- sorting: every list is sorted as uint32 ids by SortIds ----
// One stable merge sort, not a std::sort / std::stable_sort per comparator (each stamped out ~1.5-2.5 KB).
// It also makes fewer comparisons than std::sort, which is what counts with StrCmpLogicalW: 100k paths
// sort in ~365 ms against std::sort's ~425. `cmp` returns <0 / 0 / >0; equal ids keep their order.
typedef int (*IdCmp)(void* ctx, uint32_t a, uint32_t b);
static void MergeSortIds(uint32_t* v, uint32_t* tmp, size_t n, IdCmp cmp, void* ctx) {
    if (n <= 12) {   // short runs: insertion sort
        for (size_t i = 1; i < n; i++) {
            uint32_t x = v[i];
            size_t j = i;
            for (; j > 0 && cmp(ctx, v[j - 1], x) > 0; j--) v[j] = v[j - 1];
            v[j] = x;
        }
        return;
    }
    size_t h = n / 2;
    MergeSortIds(v, tmp, h, cmp, ctx);
    MergeSortIds(v + h, tmp, n - h, cmp, ctx);
    if (cmp(ctx, v[h - 1], v[h]) <= 0) return;   // halves already in order (common for re-sorts)
    memcpy(tmp, v, h * sizeof(uint32_t));
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) v[k++] = cmp(ctx, v[j], tmp[i]) < 0 ? v[j++] : tmp[i++];
    while (i < h) v[k++] = tmp[i++];
}
template <class Cmp> static void SortIds(uint32_t* v, size_t n, Cmp cmp) {
    std::vector<uint32_t> tmp(n / 2 + 1);
    MergeSortIds(v, tmp.data(), n, [](void* c, uint32_t a, uint32_t b) { return (*(Cmp*)c)(a, b); }, &cmp);
}
template <class Cmp> static void SortIds(std::vector<uint32_t>& v, Cmp cmp) { SortIds(v.data(), v.size(), cmp); }
static std::vector<uint32_t> Iota(size_t n) {   // 0, 1, ... n-1
    std::vector<uint32_t> v(n);
    for (uint32_t i = 0; i < n; i++) v[i] = i;
    return v;
}
static int Cmp3(uint32_t a, uint32_t b) { return a < b ? -1 : a > b ? 1 : 0; }
// Reorders v in place so that v[i] becomes the old v[order[i]] (order from SortIds; it is used up).
template <class T> static void Permute(std::vector<T>& v, std::vector<uint32_t>& order) {
    for (uint32_t i = 0; i < order.size(); i++) {
        if (order[i] == i) continue;
        T first = std::move(v[i]);   // walk the cycle through i, pulling each element into place
        uint32_t j = i;
        while (order[j] != i) {
            uint32_t next = order[j];
            v[j] = std::move(v[next]);
            order[j] = j;
            j = next;
        }
        v[j] = std::move(first);
        order[j] = j;
    }
}

// ---- HashIndex: the hash table behind every lookup (album keys, tag strings, covers) ----
// Open addressing over uint32 ids (linear probing, at most half full); the caller hashes and compares,
// and keeps the items. An unordered_map would link libc++'s prebuilt hash.cpp (see above).
struct HashIndex {
    static constexpr uint32_t kEmpty = UINT32_MAX;
    std::vector<uint32_t> slots;
    uint32_t used = 0;
    // The slot for the item with hash `h` that `is(id)` recognizes: its id, or kEmpty if it isn't there
    // (to add it, store its id in that slot, then call Added).
    template <class Is> uint32_t& Find(uint32_t h, Is is) {
        if (slots.empty()) slots.assign(64, kEmpty);
        uint32_t mask = (uint32_t)slots.size() - 1, i = h & mask;
        while (slots[i] != kEmpty && !is(slots[i])) i = (i + 1) & mask;
        return slots[i];
    }
    template <class HashOf> void Added(HashOf hashOf) {   // hashOf(id) = that item's hash
        if (++used * 2 <= slots.size()) return;
        std::vector<uint32_t> old;
        old.swap(slots);
        slots.assign(old.size() * 2, kEmpty);
        uint32_t mask = (uint32_t)slots.size() - 1;
        for (uint32_t id : old) {
            if (id == kEmpty) continue;
            uint32_t i = hashOf(id) & mask;
            while (slots[i] != kEmpty) i = (i + 1) & mask;
            slots[i] = id;
        }
    }
    template <class HashOf> void Erase(uint32_t& slot, HashOf hashOf) {   // `slot` from Find
        uint32_t mask = (uint32_t)slots.size() - 1, i = (uint32_t)(&slot - slots.data()), j = i;
        for (;;) {   // pull later entries of the probe run back over the gap
            j = (j + 1) & mask;
            if (slots[j] == kEmpty) break;
            uint32_t k = hashOf(slots[j]) & mask;   // its home slot; it may move back only past it
            if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
            slots[i] = slots[j];
            i = j;
        }
        slots[i] = kEmpty;
        used--;
    }
    void Clear() { slots.clear(); used = 0; }
};
static uint32_t HashText(const wchar_t* s, size_t n) {   // FNV-1a
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u;
    return h;
}
static uint32_t HashId(uint32_t x) { x *= 0x9E3779B1u; return x ^ (x >> 15); }

// ---------------------------------------------------------------------------
// Constants / IDs
// ---------------------------------------------------------------------------
enum {
    IDC_ADD = 100, IDC_SETTINGS, IDC_SEARCH, IDC_LIST, IDC_PREV, IDC_PLAY, IDC_NEXT,
    IDC_SEEK, IDC_VOL, IDC_TIME, IDC_NOWPLAYING, IDC_STATUS, IDC_VOLICON, IDC_LIBRARY,
    IDC_TAB_ALBUMS, IDC_TAB_ARTISTS, IDC_BACK, IDC_DETAIL_TITLE, IDC_SORT, IDC_HOME,
    IDC_MORE, IDC_TAB_PLAYLISTS, IDC_RENAME, IDC_QUEUE, IDC_TAB_SONGS, IDC_PLAY_ALL, IDC_SHUFFLE, IDC_NPCOVER,
    IDM_RESCAN = 300, IDM_SORT_BASE = 400, IDM_REMOVE_BASE = 1000,
    IDM_QUEUE_ADD = 1980, IDM_QUEUE_CLEAR, IDM_SORT_DIR,   // IDM_SORT_DIR: lParam 1 = descending
    IDM_KEY_LOCAL, IDM_KEY_GLOBAL,                          // Keybinds rows in the settings menu
    IDM_UPDATE,                                             // settings menu: Check for updates
    IDM_QUEUE_BASE = 3000,   // + queue index (play now / remove)
    IDM_AUTO_BASE = 4000,                                           // + autoplay pick index (play now)
    IDM_PL_REMOVE = 1990, IDM_PL_RENAME, IDM_PL_DELETE, IDM_ADDTO_NEW, IDM_ADDTO_BASE = 2000,
    IDT_POS = 1, IDT_SEARCH = 2, IDT_EQ = 3, IDT_SLEEP = 4, IDT_VOLPCT = 5,
    HK_PLAYPAUSE = 1, HK_NEXT, HK_PREV, HK_STOP, HK_GLOBAL,
};
// Test scripts drive a running copy with WM_COMMAND by number (see CLAUDE.md): append new IDs, don't insert.
static_assert(IDC_LIBRARY == 113 && IDC_HOME == 119, "control IDs used by test scripts moved");
enum {
    WM_APP_SCANDONE = WM_APP + 1, // wParam = generation, lParam = Library*
    WM_APP_SCANPROG,              // wParam = generation, lParam = count
    WM_APP_MEDIA,                 // wParam = MF_MEDIA_ENGINE_EVENT
    WM_APP_META,                  // wParam = generation, lParam = number of tracks with tags read
    WM_APP_THUMB,                 // lParam = ThumbResult*
    WM_APP_UPDATE,                // lParam = std::wstring* latest tag ("" = check failed)
};
static const wchar_t* kAppName = L"Bagel";
static const wchar_t* kVersionTag = L"v1.1.0";   // keep in step with app.rc's VERSIONINFO (release tags are v<version>)
static const int SEEK_RANGE = 10000;

// AMOLED palette: pure black background, near-black surfaces
static const COLORREF kBg = RGB(0, 0, 0), kEditBg = RGB(11, 11, 11),
                      kButtonHot = RGB(36, 36, 36), kButtonDown = RGB(48, 48, 48),
                      kText = RGB(232, 232, 232), kDim = RGB(150, 150, 150), kTrack = RGB(56, 56, 56),
                      kRowHot = RGB(18, 18, 18), kRowSel = RGB(32, 32, 32),
                      kAccent = RGB(239, 83, 80);
static HBRUSH g_bgBrush, g_editBrush;

// ---------------------------------------------------------------------------
// Library: all paths live in one contiguous pool (cache friendly, few allocs)
// ---------------------------------------------------------------------------
struct Track {
    uint32_t path;     // offset into pool of the full path (NUL terminated)
    uint16_t dirOff;   // offset (within path) of parent folder name
    uint16_t nameOff;  // offset of the file name
    uint16_t extOff;   // offset of the '.' before the extension
    uint32_t added;    // file creation time, in minutes since 1601 (for "Recently added")
};

struct Meta {          // tags, read after the scan; the strings live in Library's string blocks (never null)
    const wchar_t *title = L"", *artist = L"", *album = L"", *albumArtist = L"";
    uint16_t year = 0;
    uint16_t trackNo = 0;
    uint32_t seconds = 0;   // length
};

struct Library {
    std::vector<wchar_t> pool;
    std::vector<Track> tracks;
    Meta* meta = nullptr;                 // one per track, written by the scan thread
    std::atomic<uint32_t> metaDone{0};    // meta[0, metaDone) is complete and safe to read
    std::atomic<long> refs{1};            // the UI and the scan thread each hold one
    LONG gen = 0;
    // Tag text, written only by the scan thread: fixed blocks, so pointers stay valid as more are added.
    std::vector<wchar_t*> strBlocks;
    wchar_t* strNext = nullptr;
    size_t strLeft = 0;
    wchar_t* AllocStr(size_t n) {
        if (n > strLeft) {
            strLeft = std::max<size_t>(n, 16384);
            strNext = new wchar_t[strLeft];
            strBlocks.push_back(strNext);
        }
        wchar_t* p = strNext;
        strNext += n;
        strLeft -= n;
        return p;
    }
    ~Library() {
        delete[] meta;
        for (wchar_t* b : strBlocks) delete[] b;
    }
    const wchar_t* Path(uint32_t i) const { return pool.data() + tracks[i].path; }
};
static void ReleaseLib(Library* lib) {
    if (lib->refs.fetch_sub(1) == 1) delete lib;
}

static Library* g_lib = new Library;
static volatile LONG g_libGen = 0;             // generation of g_lib (thumbnail requests carry it)
static std::vector<uint32_t> g_view;           // indices into g_lib->tracks after filtering
static bool g_viewSorted = true;               // g_view ascending (false when inside an album or user-sorted)

// Song-list order chosen from the funnel menu (saved in settings). Default = folder order,
// or track order inside an album / artist.
enum { ORDER_DEFAULT, ORDER_TITLE, ORDER_ARTIST, ORDER_ALBUM, ORDER_YEAR, ORDER_LENGTH, ORDER_ADDED, ORDER_COUNT };
static int g_sortKey = ORDER_DEFAULT;
static bool g_sortReverse = false;
static bool g_shuffled = false;     // the open album/artist/playlist shows (and so plays) in shuffled order
static uint32_t g_shuffleSeed = 1;

// Albums = tracks sharing an album tag inside one folder (no tag: the folder itself).
struct Album {
    std::wstring key, name, artist;   // key = folder path + lower-cased album name
    std::vector<uint32_t> tracks;     // in track-number order
    uint16_t year = 0;
};
static std::vector<Album> g_albums;
static uint32_t g_albumsAt = 0;       // tracks with tags that the last BuildAlbums saw
// Artists = albums grouped by their displayed artist (so a featured guest doesn't become an artist).
struct Artist {
    std::wstring name;
    std::vector<uint32_t> albums;     // indices into g_albums, oldest first
};
static std::vector<Artist> g_artists;

// Library page: a grid of albums or artists (tab). Opening one shows its tracks in the song list.
// TAB_SONGS (all songs, details view) is shown first, then Playlists, Albums, Artists.
enum { TAB_ALBUMS, TAB_ARTISTS, TAB_PLAYLISTS, TAB_SONGS };

// Playlists: ordered file paths, saved to playlists.txt next to the settings. Paths (not track
// indices) so they survive rescans; entries whose file is gone are simply not shown.
struct Playlist {
    std::wstring name;
    std::vector<std::wstring> paths;
};
static std::vector<Playlist> g_playlists;
static std::wstring g_playlistsPath;
static const uint32_t kNewTile = 0xFFFFFFFF;   // grid entry for the "+ New playlist" tile
static std::vector<int> g_viewEntry;           // in a playlist view: playlist entry behind each row

enum { LOOP_OFF, LOOP_TRACK, LOOP_LIST };
static int g_loop = LOOP_OFF;
static UINT g_keyLocal = 'K';                   // play/pause while Bagel is focused (virtual key, 0 = none; saved)
static UINT g_keyGlobal = VK_F9;                // play/pause from anywhere, via RegisterHotKey (saved)
static bool g_autoplay = false;                // keep playing similar songs once the list runs out (saved)
static int g_sleepMin = 0;                     // sleep timer: minutes chosen, kSleepEndOfTrack, or 0 = off (not saved)
static ULONGLONG g_sleepAt = 0;                // when it pauses (GetTickCount64), for a minutes timer
constexpr int kSleepEndOfTrack = -1;
enum { OPEN_NONE, OPEN_ALBUM, OPEN_ARTIST, OPEN_PLAYLIST };
static std::vector<uint32_t> g_gridView;       // indices into g_albums / g_artists / g_playlists after the search filter
static bool g_libraryMode = false;             // the list is showing a grid (a tab other than Songs)
static int g_libTab = TAB_SONGS;
static int g_openKind = OPEN_NONE;             // what the song list is limited to
static std::wstring g_openKey;                 // album key, artist or playlist name (compare g_openKind, not this:
                                               // a playlist can be named "")
static int g_openIndex = -1;                   // its index in g_albums / g_artists (-1 until found after a rebuild)
// Grid order per grid tab (by TAB_*), from the same sort menu: an ORDER_* key (only Default, Title = name,
// Year and Recently added apply) and a direction. Saved as "gridsort=a,b,c" (key * 2 + reverse).
static int g_gridSort[3] = {};
static bool g_gridRev[3] = {};
static std::vector<std::wstring> g_folders;
static volatile LONG g_scanGen = 0;
static bool g_scanning = false;

static const Meta* MetaOf(uint32_t i) {
    return (g_lib->meta && i < g_lib->metaDone.load(std::memory_order_acquire)) ? &g_lib->meta[i] : nullptr;
}

static bool IsAudioExt(const wchar_t* dot) {
    // dot points at '.', compare the extension case-insensitively
    static const wchar_t* exts[] = { L"mp3", L"flac", L"wav", L"m4a", L"aac", L"wma",
                                     L"aif", L"aiff", L"ogg", L"opus", L"mp2", L"ac3" };
    const wchar_t* e = dot + 1;
    size_t n = wcslen(e);
    if (n < 2 || n > 4) return false;
    for (const wchar_t* x : exts)
        if (_wcsicmp(e, x) == 0) return true;
    return false;
}

// Tag strings repeat a lot (artist, album on every track): each distinct one is stored once in the
// library's string blocks. Scan thread only; the map is dropped when tag reading ends.
struct Interner {
    Library* lib;
    std::vector<std::wstring_view> strs;   // each distinct string, stored once in the library
    HashIndex index;                       // over strs
    const wchar_t* Add(const wchar_t* s) {
        size_t n = wcslen(s);
        if (!n) return L"";
        std::wstring_view v(s, n);
        uint32_t& slot = index.Find(HashText(s, n), [&](uint32_t id) { return strs[id] == v; });
        if (slot != HashIndex::kEmpty) return strs[slot].data();
        wchar_t* p = lib->AllocStr(n + 1);
        memcpy(p, s, (n + 1) * sizeof(wchar_t));
        slot = (uint32_t)strs.size();
        strs.push_back(std::wstring_view(p, n));
        index.Added([&](uint32_t id) { return HashText(strs[id].data(), strs[id].size()); });
        return p;
    }
};

static void ReadMeta(const wchar_t* path, Meta& m, Interner& in) {
    IPropertyStore* ps = nullptr;
    if (FAILED(SHGetPropertyStoreFromParsingName(path, nullptr, GPS_DEFAULT, IID_IPropertyStore, (void**)&ps)))
        return;
    auto str = [ps, &in](REFPROPERTYKEY key, const wchar_t*& out) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(key, &v)) && v.vt != VT_EMPTY) {
            PWSTR s = nullptr;   // joins multi-value fields (several artists) with "; "
            if (SUCCEEDED(PropVariantToStringAlloc(v, &s))) { out = in.Add(s); CoTaskMemFree(s); }
        }
        PropVariantClear(&v);
    };
    str(PKEY_Title, m.title);
    str(PKEY_Music_Artist, m.artist);
    str(PKEY_Music_AlbumArtist, m.albumArtist);
    if (!*m.artist) m.artist = m.albumArtist;
    str(PKEY_Music_AlbumTitle, m.album);
    auto num = [ps](REFPROPERTYKEY key) -> uint16_t {
        PROPVARIANT v;
        PropVariantInit(&v);
        uint16_t out = 0;
        if (SUCCEEDED(ps->GetValue(key, &v)) && v.vt == VT_UI4 && v.ulVal < 10000) out = (uint16_t)v.ulVal;
        PropVariantClear(&v);
        return out;
    };
    m.year = num(PKEY_Media_Year);
    m.trackNo = num(PKEY_Music_TrackNumber);
    PROPVARIANT v;   // duration is in 100 ns units
    PropVariantInit(&v);
    if (SUCCEEDED(ps->GetValue(PKEY_Media_Duration, &v)) && v.vt == VT_UI8)
        m.seconds = (uint32_t)(v.uhVal.QuadPart / 10000000ull);
    PropVariantClear(&v);
    ps->Release();
}

// Folders a scan never enters (only below a chosen folder, never the folder itself): Windows and
// program files are full of system and game sound effects, not music. Matters most for the
// whole-drive scan on first launch. System names count only on a drive root (C:\Windows), so an
// album folder called "Recovery" still gets scanned; AppData sits under every user folder.
static bool IsSkippedDir(const wchar_t* name, bool onDriveRoot) {
    if (_wcsicmp(name, L"AppData") == 0) return true;
    if (!onDriveRoot) return false;
    static const wchar_t* skip[] = { L"Windows", L"Windows.old", L"Program Files", L"Program Files (x86)",
                                     L"ProgramData", L"$Recycle.Bin", L"$WinREAgent", L"Recovery", L"PerfLogs" };
    for (const wchar_t* s : skip)
        if (_wcsicmp(name, s) == 0) return true;
    return false;
}

struct ScanJob {
    HWND hwnd;
    LONG gen;
    std::vector<std::wstring> roots;
};

// Walks the folders, hands the sorted library to the UI, then fills in tags in the background.
static DWORD WINAPI ScanThread(void* param) {
    ScanJob* job = (ScanJob*)param;
    Library* lib = new Library;
    lib->pool.reserve(1 << 20);
    lib->tracks.reserve(4096);

    std::vector<std::wstring> stack(job->roots.rbegin(), job->roots.rend());
    std::wstring pat;
    WIN32_FIND_DATAW fd;
    size_t lastReport = 0;
    bool cancelled = false;

    while (!stack.empty()) {
        if (job->gen != g_scanGen) { cancelled = true; break; }
        pat = std::move(stack.back());
        stack.pop_back();
        if (pat.empty()) continue;
        if (pat.back() != L'\\') pat += L'\\';
        size_t base = pat.size();
        pat += L'*';

        HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                    nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;

        // locate the parent folder name once per directory
        size_t dirOff = 0;
        if (base >= 2) {
            for (size_t i = base - 1; i-- > 0;)
                if (pat[i] == L'\\') { dirOff = i + 1; break; }
        }

        bool onDriveRoot = base == 3 && pat[1] == L':';   // pat is "X:\*"
        size_t firstSub = stack.size();
        do {
            const wchar_t* n = fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
                if (fd.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SYSTEM)) continue;
                if (IsSkippedDir(n, onDriveRoot)) continue;
                stack.emplace_back(pat, 0, base);
                stack.back() += n;
                continue;
            }
            const wchar_t* dot = wcsrchr(n, L'.');
            if (!dot || dot == n || !IsAudioExt(dot)) continue;
            size_t nlen = wcslen(n);
            if (base + nlen >= 0xFFFF) continue;

            Track t;
            t.path = (uint32_t)lib->pool.size();
            t.dirOff = (uint16_t)dirOff;
            t.nameOff = (uint16_t)base;
            t.extOff = (uint16_t)(base + (dot - n));
            t.added = (uint32_t)((((uint64_t)fd.ftCreationTime.dwHighDateTime << 32) | fd.ftCreationTime.dwLowDateTime)
                                 / (10000000ull * 60));
            lib->pool.insert(lib->pool.end(), pat.data(), pat.data() + base);
            lib->pool.insert(lib->pool.end(), n, n + nlen + 1);
            lib->tracks.push_back(t);
        } while (FindNextFileW(h, &fd));
        FindClose(h);

        // visit sub-directories in alphabetical order (stack is LIFO)
        std::reverse(stack.begin() + firstSub, stack.end());

        if (lib->tracks.size() - lastReport >= 1000) {
            lastReport = lib->tracks.size();
            PostMessageW(job->hwnd, WM_APP_SCANPROG, job->gen, (LPARAM)lastReport);
        }
    }

    if (cancelled) {
        delete lib;
        delete job;
        return 0;
    }

    const wchar_t* pool = lib->pool.data();
    {
        std::vector<uint32_t> order = Iota(lib->tracks.size());
        SortIds(order, [&](uint32_t a, uint32_t b) {
            return StrCmpLogicalW(pool + lib->tracks[a].path, pool + lib->tracks[b].path);
        });
        Permute(lib->tracks, order);   // in place: no second copy of a big library's track list
    }
    // drop duplicates (overlapping folders)
    auto end = std::unique(lib->tracks.begin(), lib->tracks.end(), [pool](const Track& a, const Track& b) {
        return _wcsicmp(pool + a.path, pool + b.path) == 0;
    });
    lib->tracks.erase(end, lib->tracks.end());
    // the 2 MB pool reserve (and vector growth slack) would otherwise stay allocated for the library's life
    lib->pool.shrink_to_fit();
    lib->tracks.shrink_to_fit();

    uint32_t n = (uint32_t)lib->tracks.size();
    lib->meta = new Meta[n];
    lib->gen = job->gen;
    lib->refs = 2;
    if (!PostMessageW(job->hwnd, WM_APP_SCANDONE, job->gen, (LPARAM)lib)) {
        delete lib;
        delete job;
        return 0;
    }

    // The list is already usable; tags arrive in order and the UI repaints as batches land.
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Interner in{ lib, {} };
    for (uint32_t i = 0; i < n && job->gen == g_scanGen; i++) {
        ReadMeta(lib->Path(i), lib->meta[i], in);
        lib->metaDone.store(i + 1, std::memory_order_release);
        if ((i + 1) % 64 == 0 || i + 1 == n) PostMessageW(job->hwnd, WM_APP_META, job->gen, i + 1);
    }
    CoUninitialize();
    ReleaseLib(lib);
    delete job;
    return 0;
}

// ---------------------------------------------------------------------------
// Album art: a worker thread asks Windows' thumbnail providers for the embedded cover
// of rows that are on screen. Newest requests first, so fast scrolling stays snappy.
// ---------------------------------------------------------------------------
static HWND g_hwnd;
static UINT g_dpi = 96;
static int S(int v) { return MulDiv(v, (int)g_dpi, 96); }

// Cache key = track * 2 + (1 for the large album-grid size, 0 for the small row size).
struct ThumbReq { uint32_t key; LONG gen; int size; std::wstring path; };
struct ThumbResult { uint32_t key; LONG gen; HBITMAP bmp; };
static CRITICAL_SECTION g_thumbLock;
static std::vector<ThumbReq> g_thumbQueue;
static HANDLE g_thumbWake;
struct Thumb { uint32_t key; HBITMAP bmp; };   // bmp nullptr = pending or no art
static std::vector<Thumb> g_thumbs;            // UI thread only, any order
static HashIndex g_thumbIndex;                 // key -> index in g_thumbs
static uint32_t& ThumbSlot(uint32_t key) {
    return g_thumbIndex.Find(HashId(key), [key](uint32_t id) { return g_thumbs[id].key == key; });
}
static Thumb* FindThumb(uint32_t key) {
    uint32_t id = ThumbSlot(key);
    return id == HashIndex::kEmpty ? nullptr : &g_thumbs[id];
}
static void EraseThumb(uint32_t key) {
    uint32_t& slot = ThumbSlot(key);
    uint32_t id = slot;
    if (id == HashIndex::kEmpty) return;
    g_thumbIndex.Erase(slot, [](uint32_t i) { return HashId(g_thumbs[i].key); });
    if (id + 1 != g_thumbs.size()) {   // the last entry fills the hole
        g_thumbs[id] = g_thumbs.back();
        ThumbSlot(g_thumbs[id].key) = id;
    }
    g_thumbs.pop_back();
}
static size_t g_thumbBytes = 0;                          // pixel memory held by g_thumbs

static DWORD WINAPI ThumbThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        WaitForSingleObject(g_thumbWake, INFINITE);
        for (;;) {
            ThumbReq req;
            EnterCriticalSection(&g_thumbLock);
            bool any = !g_thumbQueue.empty();
            if (any) { req = std::move(g_thumbQueue.back()); g_thumbQueue.pop_back(); }
            LeaveCriticalSection(&g_thumbLock);
            if (!any) break;
            if (req.gen != g_libGen) continue;

            HBITMAP bmp = nullptr;
            IShellItemImageFactory* f = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(req.path.c_str(), nullptr, IID_IShellItemImageFactory, (void**)&f))) {
                if (FAILED(f->GetImage(SIZE{ req.size, req.size }, SIIGBF_THUMBNAILONLY, &bmp))) bmp = nullptr;
                f->Release();
            }
            ThumbResult* r = new ThumbResult{ req.key, req.gen, bmp };
            if (!PostMessageW(g_hwnd, WM_APP_THUMB, 0, (LPARAM)r)) {
                if (bmp) DeleteObject(bmp);
                delete r;
            }
        }
    }
}

static int ThumbSize() { return S(32); }
static int CoverSize() { return S(150); }   // album grid

static void ClearThumbs() {
    EnterCriticalSection(&g_thumbLock);
    g_thumbQueue.clear();
    LeaveCriticalSection(&g_thumbLock);
    for (Thumb& t : g_thumbs)
        if (t.bmp) DeleteObject(t.bmp);
    g_thumbs.clear();
    g_thumbIndex.Clear();
    g_thumbBytes = 0;
}

static void RequestThumb(uint32_t key) {
    // shortcut: whole cache is dropped past 400 covers or 32 MB of pixels (grid covers are ~90 KB each
    // at 100% scaling, ~200 KB at 150%; a screenful stays far below the budget, so this can't thrash);
    // an LRU would be needed for huge visible churn
    if (g_thumbs.size() > 400 || g_thumbBytes > (32u << 20)) ClearThumbs();
    ThumbSlot(key) = (uint32_t)g_thumbs.size();   // only asked for keys it doesn't have
    g_thumbs.push_back({ key, nullptr });
    g_thumbIndex.Added([](uint32_t i) { return HashId(g_thumbs[i].key); });
    EnterCriticalSection(&g_thumbLock);
    g_thumbQueue.push_back({ key, g_libGen, (key & 1) ? CoverSize() : ThumbSize(), g_lib->Path(key >> 1) });
    if (g_thumbQueue.size() > 48) {   // rows scrolled away: forget them so they are asked for again later
        size_t drop = g_thumbQueue.size() - 48;
        for (size_t k = 0; k < drop; k++) EraseThumb(g_thumbQueue[k].key);
        g_thumbQueue.erase(g_thumbQueue.begin(), g_thumbQueue.begin() + drop);
    }
    LeaveCriticalSection(&g_thumbLock);
    SetEvent(g_thumbWake);
}

// ---------------------------------------------------------------------------
// Playback: IMFMediaEngine (audio only)
// ---------------------------------------------------------------------------
class EngineNotify : public IMFMediaEngineNotify {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IMFMediaEngineNotify) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }   // static lifetime
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP EventNotify(DWORD ev, DWORD_PTR, DWORD) override {
        switch (ev) {
        case MF_MEDIA_ENGINE_EVENT_ENDED:
        case MF_MEDIA_ENGINE_EVENT_ERROR:
        case MF_MEDIA_ENGINE_EVENT_PLAYING:
        case MF_MEDIA_ENGINE_EVENT_PAUSE:
        case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
            PostMessageW(g_hwnd, WM_APP_MEDIA, ev, 0);
            break;
        }
        return S_OK;
    }
};
static EngineNotify g_notify;
static IMFMediaEngine* g_engine = nullptr;

static int32_t g_cur = -1;          // current track index in g_lib (or -1)
static int g_curRow = -1;           // the g_view row it was played from (may be stale; see CurrentRow)
static int g_listPos = -1;          // the g_view row Next continues from (unchanged while queued songs play)
static std::vector<std::wstring> g_queue;   // paths, so a rescan doesn't scramble it; not saved
static std::vector<std::wstring> g_auto;    // autoplay picks (paths), played in order once the list ends
static std::wstring g_autoSeed;             // the song (end of the list) they were picked to follow
static bool g_autoActive = false;           // an autoplay pick is playing; new picks then follow it
static std::vector<std::wstring> g_recent;  // songs played lately, which autoplay avoids
static std::wstring g_curPath;      // survives rescans
static bool g_loaded = false;
static bool g_dragging = false;
static int g_volume = 80;
static int g_errorStreak = 0;

static bool InitEngine() {
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
    IMFMediaEngineClassFactory* factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IMFMediaEngineClassFactory, (void**)&factory)))
        return false;
    IMFAttributes* attr = nullptr;
    MFCreateAttributes(&attr, 2);
    attr->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, &g_notify);
    attr->SetUINT32(MF_MEDIA_ENGINE_AUDIO_CATEGORY, AudioCategory_Media);
    HRESULT hr = factory->CreateInstance(MF_MEDIA_ENGINE_AUDIOONLY, attr, &g_engine);
    attr->Release();
    factory->Release();
    return SUCCEEDED(hr);
}

// ---------------------------------------------------------------------------
// UI state
// ---------------------------------------------------------------------------
static HWND g_settings, g_search, g_list, g_prev, g_play, g_next;
static HWND g_tabAlbums, g_tabArtists, g_back, g_detailTitle;   // Library sub-bar
static HWND g_sortBtn;              // funnel inside the right end of the search box
static HWND g_more;                 // three dots right of the volume slider (loop menu)
static HWND g_queueBtn;             // queue list, left of g_more
static HWND g_tabPlaylists, g_tabSongs;
static HWND g_playAll, g_shuffleBtn;   // right end of an album/artist/playlist heading
static HWND g_renameEdit;           // shown over the heading while renaming a playlist
static bool g_renaming = false;
static bool g_muted = false;        // speaker click; the slider keeps its position
static HWND g_seek, g_vol, g_volIcon, g_time, g_nowPlaying, g_npCover, g_status;
static HWND g_scroll;               // slim scroll bar drawn over the list's (clipped-away) native one
static HWND g_hotButton;            // owner-drawn button under the mouse
static int g_hotRow = -1;           // list row under the mouse
static RECT g_searchBox;            // rounded frame painted around the borderless search edit
// Full view (clicking the now-playing title): big cover, title and artist painted by the main
// window over the controls, and the queue in its own panel on the right (QueueProc).
static bool g_fullView = false;
static HWND g_queuePanel;
static RECT g_fullCover, g_fullTitle, g_fullSub, g_fullArea;   // g_fullArea: the three together
static HFONT g_font, g_fontBold, g_fontTitle, g_fontIcon, g_fontIconLarge, g_fontIconBig;
static std::wstring g_settingsPath;

static void TrackTitle(uint32_t i, wchar_t* out, int cap) {   // file name without extension
    const Track& t = g_lib->tracks[i];
    const wchar_t* p = g_lib->pool.data() + t.path;
    int n = std::min<int>(t.extOff - t.nameOff, cap - 1);
    memcpy(out, p + t.nameOff, n * sizeof(wchar_t));
    out[n] = 0;
}
static void TrackFolder(uint32_t i, wchar_t* out, int cap) {
    const Track& t = g_lib->tracks[i];
    const wchar_t* p = g_lib->pool.data() + t.path;
    int n = t.nameOff - t.dirOff;
    if (n > 0 && p[t.dirOff + n - 1] == L'\\') n--;
    n = std::min(n, cap - 1);
    memcpy(out, p + t.dirOff, n * sizeof(wchar_t));
    out[n] = 0;
}
static void DisplayTitle(uint32_t i, wchar_t* out, int cap) {  // tag title, else file name
    const Meta* m = MetaOf(i);
    if (m && *m->title) lstrcpynW(out, m->title, cap);
    else TrackTitle(i, out, cap);
}
static void DisplaySub(uint32_t i, wchar_t* out, int cap) {   // artist tag, else the folder name
    const Meta* m = MetaOf(i);
    if (m && *m->artist) lstrcpynW(out, m->artist, cap);
    else TrackFolder(i, out, cap);
}
static const wchar_t* Plural(size_t n) { return n == 1 ? L"" : L"s"; }

static void FormatTime(double s, wchar_t* out, int cap) {
    if (!(s >= 0) || s > 1e7) s = 0;  // NaN / inf guard
    int t = (int)s;
    if (t >= 3600) swprintf(out, cap, L"%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else swprintf(out, cap, L"%d:%02d", t / 60, t % 60);
}
static bool g_volShowing = false;   // the time readout shows the volume for a moment (ShowVolume)
static void ShowTime(double cur, double dur) {   // "position / length" readout
    if (g_volShowing) return;
    wchar_t a[32], b[32], buf[80];
    FormatTime(cur, a, 32);
    FormatTime(dur, b, 32);
    swprintf(buf, 80, L"%s / %s", a, b);
    wchar_t shown[80];   // a static repaints on every SetWindowText, even with the same text
    int n = GetWindowTextW(g_time, shown, 80);
    if (n != (int)wcslen(buf) || memcmp(buf, shown, n * sizeof(wchar_t)) != 0) SetWindowTextW(g_time, buf);
}

// Index of the album (by key) or artist (by name, case-insensitively) in g_albums / g_artists, or -1.
static int FindOpenIndex(int kind, const std::wstring& key) {
    if (kind == OPEN_ALBUM) {
        for (size_t i = 0; i < g_albums.size(); i++)
            if (g_albums[i].key == key) return (int)i;
    } else if (kind == OPEN_ARTIST) {
        for (size_t i = 0; i < g_artists.size(); i++)
            if (_wcsicmp(g_artists[i].name.c_str(), key.c_str()) == 0) return (int)i;
    }
    return -1;
}

// Groups every track whose tags are read into albums, sorted by artist, year, then name.
// Runs on the UI thread: when the grid opens, and as tag reading progresses.
static void BuildAlbums() {
    g_albums.clear();
    HashIndex byKey;   // over g_albums
    uint32_t done = g_lib->meta ? g_lib->metaDone.load(std::memory_order_acquire) : 0;
    g_albumsAt = done;
    wchar_t folder[260];
    for (uint32_t i = 0; i < done; i++) {
        const Meta& m = g_lib->meta[i];
        const Track& t = g_lib->tracks[i];
        std::wstring name = m.album;
        if (name.empty()) { TrackFolder(i, folder, 260); name = folder; }
        std::wstring key(g_lib->pool.data() + t.path, t.nameOff);   // folder path incl. '\'
        size_t keyLen = key.size();
        key += name;
        CharLowerBuffW(&key[keyLen], (DWORD)(key.size() - keyLen));
        uint32_t& slot = byKey.Find(HashText(key.data(), key.size()), [&](uint32_t id) { return g_albums[id].key == key; });
        uint32_t index = slot;
        if (index == HashIndex::kEmpty) {
            index = slot = (uint32_t)g_albums.size();
            Album a;
            a.key = key;
            a.name = name;
            a.artist = *m.albumArtist ? m.albumArtist : m.artist;
            g_albums.push_back(std::move(a));
            byKey.Added([](uint32_t id) { return HashText(g_albums[id].key.data(), g_albums[id].key.size()); });
        }
        Album& a = g_albums[index];
        a.year = std::max(a.year, m.year);
        a.tracks.push_back(i);
    }
    for (Album& a : g_albums) {
        // No album-artist tag: use the artist on most of its tracks (featured artists on a few tracks
        // don't count); only when no artist has at least half is it shown as a compilation.
        if (!*g_lib->meta[a.tracks.front()].albumArtist) {
            std::vector<std::pair<const wchar_t*, int>> counts;
            for (uint32_t t : a.tracks) {
                const wchar_t* ar = g_lib->meta[t].artist;
                auto c = std::find_if(counts.begin(), counts.end(),
                                      [&](const auto& p) { return _wcsicmp(p.first, ar) == 0; });
                if (c == counts.end()) counts.push_back({ ar, 1 });
                else c->second++;
            }
            auto best = std::max_element(counts.begin(), counts.end(),
                                         [](const auto& x, const auto& y) { return x.second < y.second; });
            a.artist = best->second * 2 >= (int)a.tracks.size() ? best->first : L"Various Artists";
        }
        // track-number order; untagged numbers go last, in file order
        SortIds(a.tracks, [](uint32_t x, uint32_t y) {
            uint16_t nx = g_lib->meta[x].trackNo, ny = g_lib->meta[y].trackNo;
            return Cmp3(nx ? nx : 0xFFFF, ny ? ny : 0xFFFF);
        });
    }
    {   // by artist, year, name
        std::vector<uint32_t> order = Iota(g_albums.size());
        SortIds(order, [](uint32_t x, uint32_t y) {
            const Album &a = g_albums[x], &b = g_albums[y];
            int c = StrCmpLogicalW(a.artist.c_str(), b.artist.c_str());
            if (!c) c = Cmp3(a.year, b.year);
            if (!c) c = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
            return c;
        });
        Permute(g_albums, order);
    }
    // albums are sorted by artist, so each artist is one consecutive run (names compared case-insensitively)
    g_artists.clear();
    for (uint32_t i = 0; i < g_albums.size(); i++) {
        if (g_artists.empty() || _wcsicmp(g_artists.back().name.c_str(), g_albums[i].artist.c_str()) != 0)
            g_artists.push_back({ g_albums[i].artist, {} });
        g_artists.back().albums.push_back(i);
    }
    // find the open album / artist again (indices change on every rebuild; playlists don't)
    if (g_openKind == OPEN_ALBUM || g_openKind == OPEN_ARTIST) g_openIndex = FindOpenIndex(g_openKind, g_openKey);
}

// Index of the track with this path in the current library, or -1 (tracks are sorted by path).
static int32_t FindTrack(const std::wstring& path) {
    const wchar_t* pool = g_lib->pool.data();
    auto it = std::lower_bound(g_lib->tracks.begin(), g_lib->tracks.end(), path,
        [pool](const Track& t, const std::wstring& p) { return StrCmpLogicalW(pool + t.path, p.c_str()) < 0; });
    if (it != g_lib->tracks.end() && _wcsicmp(pool + it->path, path.c_str()) == 0)
        return (int32_t)(it - g_lib->tracks.begin());
    return -1;
}

static void Relayout();

// Sets the track-count text. Its box is fixed by Layout (so the tabs never move); longer text ellipsizes.
static void SetStatus(const wchar_t* text) {
    SetWindowTextW(g_status, text);
    InvalidateRect(g_status, nullptr, TRUE);
}

static void UpdateStatus() {
    wchar_t buf[256];
    size_t total = g_lib->tracks.size();
    if (g_scanning)
        swprintf(buf, 256, L"Scanning %zu folder%s…", g_folders.size(), Plural(g_folders.size()));
    else if (g_folders.empty())
        swprintf(buf, 256, L"No folders yet — add some in Settings");
    else if (g_libraryMode) {
        static const wchar_t* nouns[] = { L"album", L"artist", L"playlist" };   // by TAB_*
        size_t n = g_gridView.size() - (!g_gridView.empty() && g_gridView[0] == kNewTile);
        swprintf(buf, 256, L"%zu %s%s", n, nouns[g_libTab], Plural(n));
    } else if (g_openKind != OPEN_NONE)
        swprintf(buf, 256, L"%zu track%s%s", g_view.size(), Plural(g_view.size()), g_shuffled ? L" · shuffled" : L"");
    else if (g_view.size() != total)
        swprintf(buf, 256, L"%zu of %zu tracks · %zu folder%s", g_view.size(), total, g_folders.size(), Plural(g_folders.size()));
    else
        swprintf(buf, 256, L"%zu track%s · %zu folder%s", total, Plural(total), g_folders.size(), Plural(g_folders.size()));
    uint32_t done = g_lib->metaDone.load(std::memory_order_acquire);
    if (!g_scanning && g_lib->meta && done < total) {
        size_t len = wcslen(buf);
        swprintf(buf + len, 256 - len, L" · reading tags %u/%zu", done, total);
    }
    if (!g_scanning && !g_folders.empty()) {   // counts are shown in brackets: "(98 tracks · 1 folder)"
        wchar_t out[260];
        swprintf(out, 260, L"(%s)", buf);
        SetStatus(out);
        return;
    }
    SetStatus(buf);
}

static bool TrackMatches(uint32_t i, const wchar_t* q) {
    // "folder\file name", then the tags once they are read
    const Track& t = g_lib->tracks[i];
    if (StrStrIW(g_lib->pool.data() + t.path + t.dirOff, q)) return true;
    const Meta* m = MetaOf(i);
    return m && (StrStrIW(m->title, q) || StrStrIW(m->artist, q) || StrStrIW(m->album, q));
}

// ---- song-list sorting (funnel menu) ----
static const Meta kNoMeta;   // stands in for tracks whose tags aren't read yet
static const Meta& MetaOrEmpty(uint32_t i) { const Meta* m = MetaOf(i); return m ? *m : kNoMeta; }

static const wchar_t* TitleKey(uint32_t i) {   // tag title, else the file name (no copy)
    const Meta* m = MetaOf(i);
    if (m && *m->title) return m->title;
    const Track& t = g_lib->tracks[i];
    return g_lib->pool.data() + t.path + t.nameOff;
}

static int CmpText(const wchar_t* a, const wchar_t* b) {   // natural order, blanks last
    bool ea = !*a, eb = !*b;
    if (ea != eb) return ea ? 1 : -1;
    return StrCmpLogicalW(a, b);
}
static int CmpNum(uint32_t a, uint32_t b) {                 // ascending, 0 (unknown) last
    if (!a != !b) return !a ? 1 : -1;
    return a < b ? -1 : a > b ? 1 : 0;
}

static void SortView() {
    if (g_sortKey == ORDER_DEFAULT) {
        if (g_sortReverse) { std::reverse(g_view.begin(), g_view.end()); g_viewSorted = false; }
        return;
    }
    // shortcut: comparisons read the tags directly; very large libraries (100k+) may take a
    // noticeable moment per re-sort — precomputed sort keys would fix that
    SortIds(g_view, [](uint32_t a, uint32_t b) {
        const Meta &ma = MetaOrEmpty(a), &mb = MetaOrEmpty(b);
        int c = 0;
        switch (g_sortKey) {
        case ORDER_TITLE: c = CmpText(TitleKey(a), TitleKey(b)); break;
        case ORDER_ARTIST:
            c = CmpText(ma.artist, mb.artist);
            if (!c) c = CmpNum(ma.year, mb.year);
            if (!c) c = CmpText(ma.album, mb.album);
            if (!c) c = CmpNum(ma.trackNo, mb.trackNo);
            break;
        case ORDER_ALBUM:
            c = CmpText(ma.album, mb.album);
            if (!c) c = CmpNum(ma.trackNo, mb.trackNo);
            break;
        case ORDER_YEAR:
            c = CmpNum(ma.year, mb.year);
            if (!c) c = CmpText(ma.artist, mb.artist);
            if (!c) c = CmpText(ma.album, mb.album);
            if (!c) c = CmpNum(ma.trackNo, mb.trackNo);
            break;
        case ORDER_LENGTH: c = CmpNum(ma.seconds, mb.seconds); break;
        case ORDER_ADDED: {   // newest first
            uint32_t ta = g_lib->tracks[a].added, tb = g_lib->tracks[b].added;
            c = ta > tb ? -1 : ta < tb ? 1 : 0;
            break;
        }
        }
        if (!c) c = Cmp3(a, b);   // ties: folder order
        return g_sortReverse ? -c : c;
    });
    g_viewSorted = false;
}

// Orders g_gridView (albums / artists / playlists) by the current grid tab's key; the "+" tile stays first.
static uint32_t AlbumAdded(uint32_t a) {   // newest track's creation time
    uint32_t t = 0;
    for (uint32_t i : g_albums[a].tracks) t = std::max(t, g_lib->tracks[i].added);
    return t;
}
static void SortGridView() {
    int tab = g_libTab, key = g_gridSort[tab];
    auto first = g_gridView.begin() + (!g_gridView.empty() && g_gridView[0] == kNewTile);
    if (key != ORDER_DEFAULT) {
        auto name = [tab](uint32_t x) {
            return (tab == TAB_ALBUMS ? g_albums[x].name : tab == TAB_ARTISTS ? g_artists[x].name : g_playlists[x].name).c_str();
        };
        std::vector<uint32_t> added;   // recently added: per album / artist, computed once
        if (key == ORDER_ADDED && tab != TAB_PLAYLISTS) {
            if (tab == TAB_ALBUMS) {
                added.resize(g_albums.size());
                for (uint32_t a = 0; a < g_albums.size(); a++) added[a] = AlbumAdded(a);
            } else {
                added.resize(g_artists.size());
                for (uint32_t a = 0; a < g_artists.size(); a++)
                    for (uint32_t al : g_artists[a].albums) added[a] = std::max(added[a], AlbumAdded(al));
            }
        }
        SortIds(g_gridView.data() + (first - g_gridView.begin()), (size_t)(g_gridView.end() - first), [&](uint32_t a, uint32_t b) {
            if (key == ORDER_YEAR && tab == TAB_ALBUMS) return CmpNum(g_albums[a].year, g_albums[b].year);
            if (key == ORDER_ADDED && !added.empty()) return Cmp3(added[b], added[a]);
            return CmpText(name(a), name(b));
        });
    }
    if (g_gridRev[tab]) std::reverse(first, g_gridView.end());
}

// Shuffle play: each row's place comes from a hash of its path and the seed, so rebuilds (search,
// tags arriving, a rescan) keep the same order. A playlist's repeated song keeps its entries' order.
static void ShuffleView() {
    std::vector<uint32_t> hash(g_view.size());
    for (size_t i = 0; i < g_view.size(); i++) {
        uint32_t h = g_shuffleSeed;
        for (const wchar_t* p = g_lib->Path(g_view[i]); *p; p++) h = (h ^ *p) * 16777619u;
        h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15;
        hash[i] = h;
    }
    std::vector<uint32_t> rows = Iota(g_view.size());   // by hash; equal hashes keep their order
    SortIds(rows, [&](uint32_t a, uint32_t b) { return Cmp3(hash[a], hash[b]); });
    std::vector<uint32_t> view(g_view.size());
    std::vector<int> entry(g_viewEntry.size());
    for (size_t i = 0; i < rows.size(); i++) {
        uint32_t row = rows[i];
        view[i] = g_view[row];
        if (!entry.empty()) entry[i] = g_viewEntry[row];
    }
    g_view.swap(view);
    g_viewEntry.swap(entry);
    g_viewSorted = false;
}

static int ViewPosOf(int32_t track) {
    if (track < 0) return -1;
    if (!g_viewSorted) {   // album/artist track order or a user sort: linear search
        auto it = std::find(g_view.begin(), g_view.end(), (uint32_t)track);
        return it != g_view.end() ? (int)(it - g_view.begin()) : -1;
    }
    auto it = std::lower_bound(g_view.begin(), g_view.end(), (uint32_t)track);
    return (it != g_view.end() && *it == (uint32_t)track) ? (int)(it - g_view.begin()) : -1;
}

// Fills g_view (the song list: one album/artist/playlist, or all tracks) through the search filter `q`.
// It stays behind the Library grid, where Next/Previous keep using it.
static void FillSongView(const wchar_t* q) {
    // the song Next carries on from (differs from g_cur while a queued song plays)
    int32_t listTrack = g_listPos >= 0 && g_listPos < (int)g_view.size() ? (int32_t)g_view[g_listPos] : g_cur;
    g_view.clear();
    g_viewEntry.clear();
    if (g_openKind == OPEN_PLAYLIST) {   // the playlist's own order; files no longer in the library are skipped
        const std::vector<std::wstring>& paths = g_playlists[g_openIndex].paths;
        for (size_t e = 0; e < paths.size(); e++) {
            int32_t t = FindTrack(paths[e]);
            if (t >= 0 && (!q[0] || TrackMatches(t, q))) { g_view.push_back(t); g_viewEntry.push_back((int)e); }
        }
        g_viewSorted = false;
    } else if (g_openKind != OPEN_NONE) {   // empty until found again (e.g. tags re-read after a rescan)
        auto add = [&](const Album& a) {
            for (uint32_t i : a.tracks)
                if (!q[0] || TrackMatches(i, q)) g_view.push_back(i);
        };
        if (g_openIndex >= 0 && g_openKind == OPEN_ALBUM) add(g_albums[g_openIndex]);
        if (g_openIndex >= 0 && g_openKind == OPEN_ARTIST)
            for (uint32_t al : g_artists[g_openIndex].albums) add(g_albums[al]);   // album by album, oldest first
        g_viewSorted = false;
    } else {
        uint32_t n = (uint32_t)g_lib->tracks.size();
        g_view.reserve(n);
        for (uint32_t i = 0; i < n; i++)
            if (!q[0] || TrackMatches(i, q)) g_view.push_back(i);
        g_viewSorted = true;
    }
    if (g_shuffled) ShuffleView();
    else if (g_openKind != OPEN_PLAYLIST) SortView();   // a playlist keeps the order you built
    g_curRow = ViewPosOf(g_cur);                   // rows moved; re-find the playing one
    g_listPos = listTrack == g_cur ? g_curRow : ViewPosOf(listTrack);
}

// Fills whichever list is showing (Library grid, or the song list) through the search filter.
static void RebuildView() {
    wchar_t q[256];
    GetWindowTextW(g_search, q, 256);
    int count;
    if (g_libraryMode) {
        g_gridView.clear();
        if (g_libTab == TAB_ALBUMS) {
            for (uint32_t a = 0; a < g_albums.size(); a++)
                if (!q[0] || StrStrIW(g_albums[a].name.c_str(), q) || StrStrIW(g_albums[a].artist.c_str(), q))
                    g_gridView.push_back(a);
        } else if (g_libTab == TAB_ARTISTS) {
            for (uint32_t a = 0; a < g_artists.size(); a++)
                if (!q[0] || StrStrIW(g_artists[a].name.c_str(), q)) g_gridView.push_back(a);
        } else {
            if (!q[0]) g_gridView.push_back(kNewTile);
            for (uint32_t p = 0; p < g_playlists.size(); p++)
                if (!q[0] || StrStrIW(g_playlists[p].name.c_str(), q)) g_gridView.push_back(p);
        }
        SortGridView();
        count = (int)g_gridView.size();
    } else {
        FillSongView(q);
        count = (int)g_view.size();
    }
    // the list remembers selection by row number, which now points at a different item
    ListView_SetItemState(g_list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_SetItemCountEx(g_list, count, 0);
    InvalidateRect(g_list, nullptr, FALSE);
    UpdateStatus();
}

static void UpdatePlayButton() {
    bool playing = g_engine && g_loaded && !g_engine->IsPaused();
    SetWindowTextW(g_play, playing ? L"" : L"");   // Segoe MDL2 Pause / Play
}

// Seeks are asynchronous: until the engine has landed near the target (or 1.5 s pass), the readout and
// bar show the target instead of the engine's stale or settling time, so they don't flick back and forth.
static double g_seekTarget = -1;
static ULONGLONG g_seekAt = 0;
static void SeekTo(double t) {
    g_engine->SetCurrentTime(t);
    g_seekTarget = t;
    g_seekAt = GetTickCount64();
}

static void UpdatePosition() {
    if (!g_engine || !g_loaded) {
        ShowTime(0, 0);
        SendMessageW(g_seek, TBM_SETPOS, TRUE, 0);
        return;
    }
    if (g_dragging) return;   // the readout follows the thumb being dragged (WM_HSCROLL)
    double cur = g_engine->GetCurrentTime();
    double dur = g_engine->GetDuration();
    if (g_seekTarget >= 0) {
        if ((!g_engine->IsSeeking() && fabs(cur - g_seekTarget) < 1.0) || GetTickCount64() - g_seekAt > 1500) g_seekTarget = -1;
        else cur = g_seekTarget;
    }
    ShowTime(cur, dur);
    if (!g_dragging && dur > 0 && dur < 1e7) {
        // Only when the thumb would move a pixel: with 10000 steps every tick changed the position, and
        // each change repaints the whole custom-drawn slider.
        LPARAM pos = (LPARAM)(cur / dur * SEEK_RANGE), old = SendMessageW(g_seek, TBM_GETPOS, 0, 0);
        RECT ch;
        SendMessageW(g_seek, TBM_GETCHANNELRECT, 0, (LPARAM)&ch);
        long w = std::max<long>(1, ch.right - ch.left);
        if ((long)(pos * w / SEEK_RANGE) != (long)(old * w / SEEK_RANGE)) SendMessageW(g_seek, TBM_SETPOS, TRUE, pos);
    }
}

// Left / Right: back or forward `by` seconds. Held keys repeat from the pending target, not the
// engine's settling time, so each press counts.
static void SeekBy(double by) {
    if (!g_engine || !g_loaded || g_dragging) return;
    double dur = g_engine->GetDuration();
    if (!(dur > 0 && dur < 1e7)) return;
    double from = g_seekTarget >= 0 ? g_seekTarget : g_engine->GetCurrentTime();
    SeekTo(std::clamp(from + by, 0.0, dur));
    UpdatePosition();
}

// The now-playing line is owner-drawn (DrawNowPlaying): bold title, then the artist in the dim regular font.
static std::wstring g_npTitle, g_npSub;
static void RefreshQueuePanel();

static void SetNowPlaying() {
    wchar_t title[260] = L"", sub[260] = L"", buf[600];
    if (g_cur >= 0) {
        DisplayTitle(g_cur, title, 260);
        DisplaySub(g_cur, sub, 260);
    } else if (!g_curPath.empty()) {
        lstrcpynW(title, PathFindFileNameW(g_curPath.c_str()), 260);
    }
    g_npTitle = title;
    g_npSub = sub;
    swprintf(buf, 600, sub[0] ? L"%s — %s" : L"%s%s", title, sub);
    SetWindowTextW(g_nowPlaying, buf);   // still the control's text, for screen readers
    InvalidateRect(g_nowPlaying, nullptr, FALSE);
    InvalidateRect(g_npCover, nullptr, FALSE);
    if (g_fullView) { InvalidateRect(g_hwnd, &g_fullArea, FALSE); RefreshQueuePanel(); }
    // window title: Bagel - Playing "Title" by Artist (the artist tag only; no "by" without one)
    const Meta* meta = g_cur >= 0 ? MetaOf((uint32_t)g_cur) : nullptr;
    const wchar_t* artist = meta && *meta->artist ? meta->artist : L"";
    if (title[0] && artist[0]) swprintf(buf, 600, L"%s - Playing \"%s\" by %s", kAppName, title, artist);
    else if (title[0]) swprintf(buf, 600, L"%s - Playing \"%s\"", kAppName, title);
    SetWindowTextW(g_hwnd, title[0] ? buf : L"Bagel Player");   // nothing loaded
}

// Global media keys are claimed only while a track is loaded, so an idle Bagel
// never steals Play/Pause from browsers or other players.
static void SetMediaKeys(bool on) {
    static bool active = false;
    if (on == active) return;
    active = on;
    if (on) {
        RegisterHotKey(g_hwnd, HK_PLAYPAUSE, MOD_NOREPEAT, VK_MEDIA_PLAY_PAUSE);
        RegisterHotKey(g_hwnd, HK_NEXT, MOD_NOREPEAT, VK_MEDIA_NEXT_TRACK);
        RegisterHotKey(g_hwnd, HK_PREV, MOD_NOREPEAT, VK_MEDIA_PREV_TRACK);
        RegisterHotKey(g_hwnd, HK_STOP, MOD_NOREPEAT, VK_MEDIA_STOP);
    } else {
        for (int id : { HK_PLAYPAUSE, HK_NEXT, HK_PREV, HK_STOP }) UnregisterHotKey(g_hwnd, id);
    }
}

// The global play/pause key is claimed for as long as Bagel runs. False if another app holds it.
static bool SetGlobalKey(UINT vk) {
    UnregisterHotKey(g_hwnd, HK_GLOBAL);
    g_keyGlobal = vk;
    return !vk || RegisterHotKey(g_hwnd, HK_GLOBAL, MOD_NOREPEAT, vk);
}

// The playing song's row in g_view, or -1. Kept by PlayRow and RebuildView, so it's O(1); it is a
// row rather than a song because a playlist can hold the same song twice.
static int CurrentRow() {
    return g_cur >= 0 && g_curRow >= 0 && g_curRow < (int)g_view.size() && g_view[g_curRow] == (uint32_t)g_cur
               ? g_curRow : -1;
}

static void RedrawRow(int row) {
    if (g_libraryMode || row < 0) return;   // the grid shows albums; g_view still holds the song list behind it
    ListView_RedrawItems(g_list, row, row);
}

// Sound-bar animation beside the playing title: three bars, bottom-aligned, in the title column.
static int g_eqTick = 0;
static RECT EqRect(int row) {
    RECT r;
    ListView_GetItemRect(g_list, row, &r, LVIR_LABEL);
    r.left += S(4);
    r.right = r.left + S(14);
    return r;
}

static void DrawEq(HDC dc, const RECT& r, bool moving, COLORREF bg = CLR_NONE) {
    int bw = S(3), gap = S(2), maxH = S(14), base = (r.top + r.bottom) / 2 + maxH / 2;
    if (bg != CLR_NONE) {   // animation frame: clear just the bars' box (the row's flat fill is behind it)
        RECT box = { r.left, base - maxH, r.left + 3 * bw + 2 * gap, base };
        SetDCBrushColor(dc, bg);
        FillRect(dc, &box, (HBRUSH)GetStockObject(DC_BRUSH));
    }
    SetDCBrushColor(dc, kAccent);
    for (int k = 0; k < 3; k++) {
        float f = moving ? 0.25f + 0.75f * fabsf(sinf(g_eqTick * (0.33f + 0.16f * k) + k * 1.7f)) : 0.25f;
        int h = std::max(S(2), (int)(maxH * f)), x = r.left + k * (bw + gap);
        RECT b = { x, base - h, x + bw, base };
        FillRect(dc, &b, (HBRUSH)GetStockObject(DC_BRUSH));
    }
}

// Position readout and bar animation run only while playing and not minimized (WM_SIZE restarts
// them on restore); the bars settle when they stop.
static void PlayTimers(bool on) {
    if (on && !IsIconic(g_hwnd)) { SetTimer(g_hwnd, IDT_POS, 250, nullptr); SetTimer(g_hwnd, IDT_EQ, 80, nullptr); }
    else { KillTimer(g_hwnd, IDT_POS); KillTimer(g_hwnd, IDT_EQ); }
    RedrawRow(CurrentRow());
}

// Nothing is playing any more (stopped, list ran out, or too many errors): release the media keys.
// Shows or hides the player bar when a song gets loaded or lost (Layout decides from g_loaded / g_cur).
static void UpdatePlayerBar() {
    static bool shown = false;
    bool player = g_loaded || g_cur >= 0;
    if (player == shown) return;
    shown = player;
    if (!player && g_fullView) { g_fullView = false; SetFocus(g_list); InvalidateRect(g_hwnd, nullptr, TRUE); }
    Relayout();
}

static void PlaybackIdle() {
    UpdatePlayerBar();
    PlayTimers(false);
    SetMediaKeys(false);
    UpdatePosition();
    UpdatePlayButton();
}

// Starts `track`; `row` is its row in g_view, or -1 (a queued song that isn't in the list shown).
static void StartTrack(int32_t track, int row) {
    int oldRow = CurrentRow();
    g_cur = track;
    g_curRow = row;
    g_curPath = g_lib->Path(track);
    g_seekTarget = -1;
    g_recent.push_back(g_curPath);
    if (g_recent.size() > 50) g_recent.erase(g_recent.begin());
    BSTR url = SysAllocString(g_curPath.c_str());
    g_engine->SetSource(url);
    SysFreeString(url);
    g_engine->Play();
    g_loaded = true;
    UpdatePlayerBar();
    SetMediaKeys(true);
    RedrawRow(oldRow);
    if (!g_libraryMode && row >= 0) ListView_EnsureVisible(g_list, row, FALSE);
    SetNowPlaying();
    PlayTimers(true);
    UpdatePosition();
    UpdatePlayButton();
}

// Plays row `row` of g_view; the list carries on from there once the queue is empty.
static void PlayRow(int row) {
    if (!g_engine || row < 0 || row >= (int)g_view.size()) return;
    g_listPos = row;
    g_autoActive = false;   // back in the list; autoplay picks follow its end again
    StartTrack((int32_t)g_view[row], row);
}

// Plays queue entry `i` (dropping it from the queue). False if its file is no longer in the library.
static bool PlayQueued(size_t i) {
    if (!g_engine || i >= g_queue.size()) return false;
    int32_t t = FindTrack(g_queue[i]);
    g_queue.erase(g_queue.begin() + i);
    if (t < 0) return false;
    StartTrack(t, ViewPosOf(t));
    return true;
}

// ---- autoplay: once the list runs out, keep going with songs picked to follow it ----
static const size_t kAutoCount = 20;  // picks kept ready (and shown in the queue)

static uint32_t g_randState = (uint32_t)GetTickCount64() | 1;   // file scope: see -fno-threadsafe-statics
static uint32_t AutoRand() {   // xorshift; quality doesn't matter here
    uint32_t& s = g_randState;
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    return s;
}

static const wchar_t* ArtistKey(uint32_t t) {   // album artist, else artist ("" until tags are read)
    const Meta* m = MetaOf(t);
    return !m ? L"" : *m->albumArtist ? m->albumArtist : m->artist;
}

static bool HasPath(const std::vector<std::wstring>& v, const wchar_t* p) {
    for (const std::wstring& s : v)
        if (_wcsicmp(s.c_str(), p) == 0) return true;
    return false;
}

// Not playing, played lately, already picked or queued, nor (inside an album/artist/playlist)
// one of the songs just heard there.
static bool AutoEligible(uint32_t t, bool skipList) {
    const wchar_t* p = g_lib->Path(t);
    if ((int32_t)t == g_cur || HasPath(g_recent, p) || HasPath(g_auto, p) || HasPath(g_queue, p)) return false;
    return !skipList || ViewPosOf((int32_t)t) < 0;
}

// Mostly another song by `artist`, sometimes anything else in the library. -1 if nothing is left.
static int32_t AutoPick(const wchar_t* artist) {
    uint32_t n = (uint32_t)g_lib->tracks.size();
    if (n == 0) return -1;
    bool skipList = g_openKind != OPEN_NONE;
    if (artist[0] && (AutoRand() & 3)) {
        std::vector<uint32_t> same;
        for (uint32_t t = 0; t < n; t++)
            if (_wcsicmp(ArtistKey(t), artist) == 0 && AutoEligible(t, skipList)) same.push_back(t);
        if (!same.empty()) return (int32_t)same[AutoRand() % same.size()];
    }
    for (int tries = 0; tries < 64; tries++) {
        uint32_t t = AutoRand() % n;
        if (AutoEligible(t, skipList)) return (int32_t)t;
    }
    return -1;
}

// Keeps kAutoCount picks ready. Until one plays they follow the last song of the list (and are picked
// again if that changes); once autoplay is playing, each new pick follows the one before it.
static void EnsureAutoplay() {
    if (!g_autoplay) { g_auto.clear(); return; }
    if (!g_autoActive) {
        int32_t seed = !g_view.empty() ? (int32_t)g_view.back() : g_cur;
        const wchar_t* seedPath = seed >= 0 ? g_lib->Path(seed) : L"";
        if (_wcsicmp(seedPath, g_autoSeed.c_str()) != 0) { g_auto.clear(); g_autoSeed = seedPath; }
    }
    int32_t base = g_autoActive ? g_cur : FindTrack(g_autoSeed);
    while (g_auto.size() < kAutoCount) {
        int32_t from = !g_auto.empty() ? FindTrack(g_auto.back()) : base;
        int32_t t = AutoPick(from >= 0 ? ArtistKey(from) : L"");
        if (t < 0) break;
        g_auto.push_back(g_lib->Path(t));
    }
}

// Plays the next autoplay pick, or `pick` (clicked in the queue). False if there's nothing to play.
static bool PlayAutoplay(const std::wstring* pick = nullptr) {
    if (!g_engine) return false;   // StartTrack needs the engine (Media Foundation failed to start)
    if (!pick) EnsureAutoplay();
    for (size_t i = 0; i < g_auto.size();) {
        if (pick && _wcsicmp(g_auto[i].c_str(), pick->c_str()) != 0) { i++; continue; }
        int32_t t = FindTrack(g_auto[i]);
        g_auto.erase(g_auto.begin() + i);
        if (t < 0) { if (pick) return false; continue; }   // file gone since it was picked
        g_autoActive = true;
        StartTrack(t, ViewPosOf(t));
        EnsureAutoplay();   // top the picks back up, now following this song
        return true;
    }
    return false;
}

// Next/previous: Next takes the queue first, then the list shown from where you left it; at the end
// it wraps when looping the playlist, otherwise autoplay carries on (if on). False = nothing to play.
static bool PlayRelative(int dir) {
    if (!g_engine) return false;   // (PlayQueued would otherwise drop queue entries without playing them)
    if (dir > 0)
        while (!g_queue.empty())
            if (PlayQueued(0)) return true;
    int n = (int)g_view.size();
    if (n == 0) return dir > 0 && g_autoplay && PlayAutoplay();
    int pos = g_listPos >= 0 && g_listPos < n ? g_listPos : CurrentRow();
    int next;
    if (pos < 0) {
        next = dir > 0 ? 0 : n - 1;
    } else {
        next = pos + dir;
        if (next < 0 || next >= n) {
            if (g_loop != LOOP_LIST) return dir > 0 && g_autoplay && PlayAutoplay();
            next = (next + n) % n;
        }
    }
    PlayRow(next);
    return true;
}

static void PlayPrev() {
    if (g_engine && g_loaded && g_engine->GetCurrentTime() > 3.0) {
        SeekTo(0);
        UpdatePosition();
    } else {
        PlayRelative(-1);
    }
}

static void PlaySelectedOrFirst() {
    int sel = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (sel < 0 && !g_view.empty()) sel = 0;
    PlayRow(sel);
}

static void TogglePlay() {
    if (!g_engine) return;
    if (!g_loaded) { PlaySelectedOrFirst(); return; }
    if (g_engine->IsPaused()) { g_engine->Play(); PlayTimers(true); }
    else g_engine->Pause();
    UpdatePlayButton();
}

static void StopPlayback() {
    if (!g_engine || !g_loaded) return;
    g_engine->Pause();
    SeekTo(0);
    PlaybackIdle();
}

// ---------------------------------------------------------------------------
// Settings (UTF-8 text file in %APPDATA%\Bagel)
// ---------------------------------------------------------------------------
static void InitSettingsPath() {
    PWSTR appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) {
        std::wstring dir = std::wstring(appdata) + L"\\Bagel";
        CreateDirectoryW(dir.c_str(), nullptr);
        g_settingsPath = dir + L"\\settings.txt";
        g_playlistsPath = dir + L"\\playlists.txt";
        CoTaskMemFree(appdata);
    }
}

static void WriteUtf8File(const std::wstring& path, const std::wstring& s) {
    if (path.empty()) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &u[0], n, nullptr, nullptr);
    // write a temp file and swap it in, so a crash mid-save never leaves an empty file behind
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    bool ok = WriteFile(h, u.data(), (DWORD)u.size(), &w, nullptr) && w == u.size() && FlushFileBuffers(h);
    CloseHandle(h);
    if (ok) MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    else DeleteFileW(tmp.c_str());
}

static std::vector<std::wstring> ReadUtf8Lines(const std::wstring& path) {
    std::vector<std::wstring> lines;
    if (path.empty()) return lines;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return lines;
    DWORD size = GetFileSize(h, nullptr), r = 0;
    if (size == INVALID_FILE_SIZE || size > (64u << 20)) { CloseHandle(h); return lines; }   // not ours
    std::string u(size, '\0');
    if (!ReadFile(h, &u[0], size, &r, nullptr)) r = 0;
    CloseHandle(h);
    int bom = r >= 3 && memcmp(u.data(), "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;   // Notepad may add one
    int n = MultiByteToWideChar(CP_UTF8, 0, u.data() + bom, (int)r - bom, nullptr, 0);
    std::wstring s(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u.data() + bom, (int)r - bom, &s[0], n);
    for (size_t i = 0; i < s.size();) {
        size_t e = s.find(L'\n', i);
        if (e == std::wstring::npos) e = s.size();
        std::wstring line = s.substr(i, e - i);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        lines.push_back(std::move(line));
        i = e + 1;
    }
    return lines;
}

static void SaveSettings() {
    std::wstring s = L"volume=" + Num(g_volume) + L"\n";
    s += L"sort=" + Num(g_sortKey) + L"\nreverse=" + (g_sortReverse ? L"1" : L"0") + L"\n";
    s += L"gridsort=";
    for (int t = 0; t < 3; t++) s += Num(g_gridSort[t] * 2 + g_gridRev[t]) + (t < 2 ? L"," : L"\n");
    s += std::wstring(L"autoplay=") + (g_autoplay ? L"1" : L"0") + L"\n";
    s += L"key=" + Num(g_keyLocal) + L"\nglobalkey=" + Num(g_keyGlobal) + L"\n";
    for (auto& f : g_folders) s += L"folder=" + f + L"\n";
    WriteUtf8File(g_settingsPath, s);
}

static void LoadSettings() {
    for (const std::wstring& line : ReadUtf8Lines(g_settingsPath)) {
        if (line.compare(0, 7, L"volume=") == 0) g_volume = std::clamp(_wtoi(line.c_str() + 7), 0, 100);
        else if (line.compare(0, 5, L"sort=") == 0) g_sortKey = std::clamp(_wtoi(line.c_str() + 5), 0, ORDER_COUNT - 1);
        else if (line.compare(0, 8, L"reverse=") == 0) g_sortReverse = _wtoi(line.c_str() + 8) != 0;
        else if (line.compare(0, 9, L"gridsort=") == 0) {
            const wchar_t* p = line.c_str() + 9;
            for (int t = 0; t < 3 && *p; t++) {
                int v = _wtoi(p);
                g_gridSort[t] = std::clamp(v / 2, 0, ORDER_COUNT - 1);
                g_gridRev[t] = v & 1;
                while (*p && *p != L',') p++;
                if (*p) p++;
            }
        }
        else if (line.compare(0, 4, L"key=") == 0) g_keyLocal = (UINT)std::clamp(_wtoi(line.c_str() + 4), 0, 254);
        else if (line.compare(0, 10, L"globalkey=") == 0) g_keyGlobal = (UINT)std::clamp(_wtoi(line.c_str() + 10), 0, 254);
        else if (line.compare(0, 9, L"autoplay=") == 0) g_autoplay = _wtoi(line.c_str() + 9) != 0;
        else if (line.compare(0, 7, L"folder=") == 0 && line.size() > 7) g_folders.push_back(line.substr(7));
    }
}

// playlists.txt: "#Name" starts a playlist, the lines after it are its file paths (paths never start with '#').
static std::wstring PlaylistsText(const std::vector<Playlist>& lists) {
    std::wstring s;
    for (const Playlist& p : lists) {
        s += L"#" + p.name + L"\n";
        for (const std::wstring& path : p.paths) s += path + L"\n";
    }
    return s;
}

static std::vector<Playlist> ParsePlaylists(const std::vector<std::wstring>& lines) {
    std::vector<Playlist> lists;
    for (const std::wstring& line : lines) {
        if (line.empty()) continue;
        if (line[0] == L'#') lists.push_back({ line.substr(1), {} });
        else if (!lists.empty()) lists.back().paths.push_back(line);
    }
    return lists;
}

static void SavePlaylists() { WriteUtf8File(g_playlistsPath, PlaylistsText(g_playlists)); }
static void LoadPlaylists() { g_playlists = ParsePlaylists(ReadUtf8Lines(g_playlistsPath)); }

// ---------------------------------------------------------------------------
// Folders
// ---------------------------------------------------------------------------
static void StartScan() {
    ScanJob* job = new ScanJob;
    job->hwnd = g_hwnd;
    job->gen = InterlockedIncrement(&g_scanGen);
    job->roots = g_folders;
    g_scanning = true;
    UpdateStatus();
    HANDLE th = CreateThread(nullptr, 0, ScanThread, job, 0, nullptr);
    if (th) {
        SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(th);
    } else {
        delete job;
        g_scanning = false;
    }
}

static void AddFolders() {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void**)&dlg)))
        return;
    FILEOPENDIALOGOPTIONS opt;
    dlg->GetOptions(&opt);
    dlg->SetOptions(opt | FOS_PICKFOLDERS | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"Choose music folders (Ctrl+click to select several)");
    bool changed = false;
    if (SUCCEEDED(dlg->Show(g_hwnd))) {
        IShellItemArray* items = nullptr;
        if (SUCCEEDED(dlg->GetResults(&items))) {
            DWORD count = 0;
            items->GetCount(&count);
            for (DWORD i = 0; i < count; i++) {
                IShellItem* it = nullptr;
                if (FAILED(items->GetItemAt(i, &it))) continue;
                PWSTR path = nullptr;
                if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    bool dup = false;
                    for (auto& f : g_folders) if (_wcsicmp(f.c_str(), path) == 0) dup = true;
                    if (!dup) { g_folders.push_back(path); changed = true; }
                    CoTaskMemFree(path);
                }
                it->Release();
            }
            items->Release();
        }
    }
    dlg->Release();
    if (changed) { SaveSettings(); StartScan(); }
}

static void SetSort(int key, bool reverse) {
    if (g_libraryMode) {   // the open grid tab's own order
        g_gridSort[g_libTab] = key;
        g_gridRev[g_libTab] = reverse;
        SaveSettings();
        RebuildView();
        ListView_EnsureVisible(g_list, 0, FALSE);
        return;
    }
    g_sortKey = key;
    g_sortReverse = reverse;
    g_shuffled = false;   // a chosen order replaces the shuffle
    InvalidateRect(g_shuffleBtn, nullptr, FALSE);
    SaveSettings();
    RebuildView();
    ListView_EnsureVisible(g_list, 0, FALSE);
}


// ---------------------------------------------------------------------------
// Drawing helpers
// ---------------------------------------------------------------------------
static void FillSolid(HDC dc, const RECT& r, COLORREF c) {
    SetDCBrushColor(dc, c);
    FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
}

static uint32_t MixPx(uint32_t dst, COLORREF col, float a) {   // DIB pixel is 0x00RRGGBB
    int dr = (dst >> 16) & 255, dg = (dst >> 8) & 255, db = dst & 255;
    int rr = (int)(dr + (GetRValue(col) - dr) * a + 0.5f);
    int gg = (int)(dg + (GetGValue(col) - dg) * a + 0.5f);
    int bb = (int)(db + (GetBValue(col) - db) * a + 0.5f);
    return (uint32_t)(rr << 16 | gg << 8 | bb);
}

// Size of the square at each corner of a rounded rect where the edge actually curves.
static int CornerSize(int w, int h, int radius) {
    float rad = std::min(radius * 0.5f, std::min(w, h) * 0.5f);
    return std::min((int)ceilf(rad), std::min(w, h) / 2);
}

// Visits the pixels of the four corner squares of rounded rect `r` with their signed distance
// to its edge (negative inside). The pixels are copied out of `dc`, changed by `fn`, and
// copied back, so any background works. Cost depends on the corner size only.
// The scratch DIB is kept between calls (UI thread only) and grows to the largest corner seen, since
// every rounded shape on screen comes through here.
static HDC g_cornerDC;
static uint32_t* g_cornerPx;
static int g_cornerCap;   // the scratch DIB is g_cornerCap x g_cornerCap

template <class F>
static void CornerPass(HDC dc, const RECT& r, int radius, F fn) {
    int w = r.right - r.left, h = r.bottom - r.top;
    int c = CornerSize(w, h, radius);
    if (c <= 0) return;
    if (c > g_cornerCap) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), c, -c, 1, 32, BI_RGB };
        uint32_t* px = nullptr;
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0);
        if (!bmp) return;
        if (!g_cornerDC) g_cornerDC = CreateCompatibleDC(nullptr);
        GdiFlush();   // a queued copy-back from the old DIB must run before it is freed
        HGDIOBJ old = SelectObject(g_cornerDC, bmp);
        if (g_cornerCap) DeleteObject(old);
        g_cornerPx = px;
        g_cornerCap = c;
    }
    float rad = std::min(radius * 0.5f, std::min(w, h) * 0.5f);
    float hx = w * 0.5f, hy = h * 0.5f;
    const int stride = g_cornerCap;
    const int cornerX[4] = { 0, w - c, 0, w - c }, cornerY[4] = { 0, 0, h - c, h - c };
    for (int k = 0; k < 4; k++) {
        int ox0 = cornerX[k], oy0 = cornerY[k];
        BitBlt(g_cornerDC, 0, 0, c, c, dc, r.left + ox0, r.top + oy0, SRCCOPY);
        GdiFlush();   // GDI batches calls: the copy must land before we touch the DIB's memory directly
        for (int y = 0; y < c; y++) {
            uint32_t* row = g_cornerPx + y * stride;
            float qy = fabsf(oy0 + y + 0.5f - hy) - (hy - rad), ey = std::max(qy, 0.0f);
            for (int x = 0; x < c; x++) {
                float qx = fabsf(ox0 + x + 0.5f - hx) - (hx - rad);
                float ex = std::max(qx, 0.0f);
                fn(row[x], sqrtf(ex * ex + ey * ey) + std::min(std::max(qx, qy), 0.0f) - rad);
            }
        }
        BitBlt(dc, r.left + ox0, r.top + oy0, c, c, g_cornerDC, 0, 0, SRCCOPY);
    }
    // Flush now: otherwise the last copy-back (and anything drawn after it) can sit in GDI's batch,
    // so a capture or a paint into a short-lived DC misses it (seen as a clipped Play button).
    GdiFlush();
}

// Rounds off the corners of something already drawn in `r` (album art) by blending the part
// outside the curve into `bg`, the colour behind it.
static void RoundCorners(HDC dc, const RECT& r, int radius, COLORREF bg) {
    CornerPass(dc, r, radius, [bg](uint32_t& p, float d) {
        float cover = std::clamp(0.5f - d, 0.0f, 1.0f);
        if (cover < 1) p = MixPx(p, bg, 1 - cover);
    });
}

// Anti-aliased rounded rectangle (GDI's RoundRect/Ellipse have hard, stair-stepped edges).
// `radius` keeps RoundRect's meaning: the corner ellipse's diameter. A 1px `border` ring is
// drawn when it differs from `fill`. Straight parts are plain GDI fills; only the corner
// squares are blended by coverage (CornerPass).
static void RoundFill(HDC dc, const RECT& r, COLORREF fill, COLORREF border, int radius) {
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    bool ring = border != fill;
    int c = CornerSize(w, h, radius);

    // straight parts: centre column band, the two side bands, then the border lines
    if (w > 2 * c) FillSolid(dc, RECT{ r.left + c, r.top, r.right - c, r.bottom }, fill);
    if (h > 2 * c) {
        FillSolid(dc, RECT{ r.left, r.top + c, r.left + c, r.bottom - c }, fill);
        FillSolid(dc, RECT{ r.right - c, r.top + c, r.right, r.bottom - c }, fill);
    }
    if (ring) {
        if (w > 2 * c) {
            FillSolid(dc, RECT{ r.left + c, r.top, r.right - c, r.top + 1 }, border);
            FillSolid(dc, RECT{ r.left + c, r.bottom - 1, r.right - c, r.bottom }, border);
        }
        if (h > 2 * c) {
            FillSolid(dc, RECT{ r.left, r.top + c, r.left + 1, r.bottom - c }, border);
            FillSolid(dc, RECT{ r.right - 1, r.top + c, r.right, r.bottom - c }, border);
        }
    }
    CornerPass(dc, r, radius, [=](uint32_t& p, float d) {
        float outer = std::clamp(0.5f - d, 0.0f, 1.0f);
        if (outer <= 0) return;
        if (ring) {
            p = MixPx(p, border, outer);
            float inner = std::clamp(0.5f - (d + 1.0f), 0.0f, 1.0f);
            if (inner > 0) p = MixPx(p, fill, inner);
        } else {
            p = MixPx(p, fill, outer);
        }
    });
}

// ---- filled icons (GDI+) for previous / play / pause / next and the speaker ----
enum { ICON_PREV, ICON_NEXT, ICON_PLAY, ICON_PAUSE, ICON_MUTE, ICON_VOL1, ICON_VOL2, ICON_VOL3, ICON_SEARCH, ICON_FILTER, ICON_COG };

// Draws icon `kind` centred in `r`. Shapes are filled and then traced with a miter-joined pen (same size
// as the old rounded trace, but sharp corners); lines get square caps.
static void DrawShapeIcon(HDC dc, const RECT& r, int kind, COLORREF col, float scale = 0.8f) {
    using namespace Gdiplus;
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    float k = g_dpi / 96.0f * scale, cx = (r.left + r.right) / 2.0f, cy = (r.top + r.bottom) / 2.0f;   // 0.8: a touch smaller than the font icons
    Color c(255, GetRValue(col), GetGValue(col), GetBValue(col));
    SolidBrush brush(c);
    auto pen = [&](float w) {   // w in 96-dpi pixels
        Pen* p = new Pen(c, w * k);
        p->SetLineJoin(LineJoinMiter);   // sharp corners, by request (they used to be rounded)
        p->SetStartCap(LineCapSquare);
        p->SetEndCap(LineCapSquare);
        return p;
    };
    // fill a polygon given in 96-dpi units around the centre, with corners rounded by `round` px
    auto blob = [&](std::initializer_list<PointF> pts, float round, float dx = 0) {
        std::vector<PointF> v;
        for (PointF p : pts) v.push_back(PointF(cx + (p.X + dx) * k, cy + p.Y * k));
        GraphicsPath path;
        path.AddPolygon(v.data(), (INT)v.size());
        g.FillPath(&brush, &path);
        Pen* p = pen(round * 2);
        g.DrawPath(p, &path);
        delete p;
    };
    auto line = [&](float x0, float y0, float x1, float y1, float w) {
        Pen* p = pen(w);
        g.DrawLine(p, cx + x0 * k, cy + y0 * k, cx + x1 * k, cy + y1 * k);
        delete p;
    };
    switch (kind) {
    case ICON_NEXT:   // triangle + bar, about 19 x 15
        blob({ PointF(-7.5f, -5.5f), PointF(1.5f, 0), PointF(-7.5f, 5.5f) }, 2);
        line(7.5f, -5.5f, 7.5f, 5.5f, 4);
        break;
    case ICON_PREV:
        blob({ PointF(7.5f, -5.5f), PointF(-1.5f, 0), PointF(7.5f, 5.5f) }, 2);
        line(-7.5f, -5.5f, -7.5f, 5.5f, 4);
        break;
    case ICON_PLAY:   // nudged right: a triangle's visual centre sits left of its box centre
        blob({ PointF(-4, -6), PointF(6, 0), PointF(-4, 6) }, 2.5f, 0.5f);
        break;
    case ICON_PAUSE:
        line(-3.5f, -5.5f, -3.5f, 5.5f, 4.5f);
        line(3.5f, -5.5f, 3.5f, 5.5f, 4.5f);
        break;
    case ICON_SEARCH: {   // round lens and a thick, round-ended handle
        Pen* p = pen(2.25f);
        float rad = 6 * k, lx = cx - 2 * k, ly = cy - 2 * k;
        g.DrawEllipse(p, lx - rad, ly - rad, rad * 2, rad * 2);
        delete p;
        line(2.75f, 2.75f, 7.5f, 7.5f, 3);
        break;
    }
    case ICON_FILTER:     // sort: three stacked, left-aligned lines, each shorter than the one above
        line(-7.5f, -5.5f, 7.5f, -5.5f, 2.75f);
        line(-7.5f, 0, 3, 0, 2.75f);
        line(-7.5f, 5.5f, -1.5f, 5.5f, 2.75f);
        break;
    case ICON_COG: {      // filled gear with rounded teeth and a hole (alternate fill)
        std::vector<PointF> v;
        const float pi = 3.14159265f;
        for (int t = 0; t < 8; t++) {
            float a = t * pi / 4;
            float rs[] = { 6.6f, 9, 9, 6.6f }, da[] = { -0.3f, -0.17f, 0.17f, 0.3f };
            for (int j = 0; j < 4; j++)
                v.push_back(PointF(cx + cosf(a + da[j]) * rs[j] * k, cy + sinf(a + da[j]) * rs[j] * k));
        }
        GraphicsPath path;   // FillModeAlternate: the inner circle becomes a hole
        path.AddPolygon(v.data(), (INT)v.size());
        float hole = 3.9f * k;
        path.AddEllipse(cx - hole, cy - hole, hole * 2, hole * 2);
        g.FillPath(&brush, &path);
        Pen* p = pen(1.5f);   // softens the teeth (and narrows the hole a little)
        g.DrawPath(p, &path);
        delete p;
        break;
    }
    default: {        // speaker: body + cone, then waves for the level or a small x when muted
        float dx = -2.25f;   // centres the widest (three-wave) form, so the speaker never shifts
        blob({ PointF(-7.5f, -3), PointF(-4, -3), PointF(0, -6), PointF(0, 6), PointF(-4, 3), PointF(-7.5f, 3) }, 1.5f, dx);
        if (kind == ICON_MUTE) {
            line(5 + dx, -3, 10.5f + dx, 3, 2);
            line(5 + dx, 3, 10.5f + dx, -3, 2);
        } else {
            Pen* p = pen(2);
            for (int w = 0; w < kind - ICON_MUTE; w++) {
                float rad = (5.5f + w * 3.5f) * k;
                g.DrawArc(p, cx + dx * k - rad, cy - rad, rad * 2, rad * 2, -40.0f, 80.0f);
            }
            delete p;
        }
    }
    }
}

static void DrawButton(const DRAWITEMSTRUCT* di) {
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    // Icon buttons: Play is a solid accent circle; the rest are bare icons with a soft round hover.
    COLORREF base = di->hwndItem == g_sortBtn ? kEditBg : kBg;   // the funnel sits inside the search box
    FillSolid(dc, r, base);
    bool primary = di->hwndItem == g_play;
    // No focus rings: a clicked button keeps keyboard focus, and the ring read as a stray white outline.
    bool down = di->itemState & ODS_SELECTED, hot = di->hwndItem == g_hotButton;

    int tab = di->hwndItem == g_tabSongs ? TAB_SONGS : di->hwndItem == g_tabPlaylists ? TAB_PLAYLISTS
            : di->hwndItem == g_tabAlbums ? TAB_ALBUMS : di->hwndItem == g_tabArtists ? TAB_ARTISTS : -1;
    if (tab >= 0) {   // pill tabs
        bool current = tab == g_libTab;
        COLORREF fill = current ? kRowSel : (hot || down) ? kRowHot : kBg;
        if (fill != kBg) RoundFill(dc, r, fill, fill, r.bottom - r.top);
        wchar_t label[32];
        GetWindowTextW(di->hwndItem, label, 32);
        HGDIOBJ of = SelectObject(dc, g_font);   // same weight on every tab; the pill marks the current one
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, current || hot ? kText : kDim);
        DrawTextW(dc, label, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, of);
        return;
    }
    int d = std::min(r.right - r.left, r.bottom - r.top);
    RECT c = { (r.left + r.right - d) / 2, (r.top + r.bottom - d) / 2, 0, 0 };
    c.right = c.left + d;
    c.bottom = c.top + d;
    if (primary) {
        COLORREF fill = kAccent;   // same red as the slider fill, hovered or not
        RoundFill(dc, c, fill, fill, d);
    } else if (down || hot) {
        COLORREF fill = down ? kButtonDown : kButtonHot;
        RoundFill(dc, c, fill, fill, d);
    }

    if (di->hwndItem == g_prev || di->hwndItem == g_next || primary || di->hwndItem == g_sortBtn || di->hwndItem == g_settings) {   // GDI+ shapes
        bool playing = g_engine && g_loaded && !g_engine->IsPaused();
        int kind = di->hwndItem == g_prev ? ICON_PREV : di->hwndItem == g_next ? ICON_NEXT
                 : di->hwndItem == g_sortBtn ? ICON_FILTER : di->hwndItem == g_settings ? ICON_COG
                 : playing ? ICON_PAUSE : ICON_PLAY;
        bool transport = di->hwndItem == g_prev || di->hwndItem == g_next || primary;
        DrawShapeIcon(dc, r, kind, (primary || hot || down) ? kText : kDim, transport ? 0.72f : 0.8f);   // transport: a bit smaller
        return;
    }
    wchar_t text[64];
    GetWindowTextW(di->hwndItem, text, 64);
    HGDIOBJ of = SelectObject(dc, (HFONT)SendMessageW(di->hwndItem, WM_GETFONT, 0, 0));
    SetBkMode(dc, TRANSPARENT);
    // red = on (shuffled order)
    bool lit = di->hwndItem == g_shuffleBtn && g_shuffled;
    SetTextColor(dc, lit ? kAccent : (primary || hot || down) ? kText : kDim);
    DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, of);
}

// Now-playing line: bold title, then the artist (or folder) in the dim regular font; both ellipsize.
static void DrawNowPlaying(const DRAWITEMSTRUCT* di) {
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    FillSolid(dc, r, kBg);
    SetBkMode(dc, TRANSPARENT);
    const UINT f = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS;
    if (g_npTitle.empty()) return;   // nothing loaded (the player bar is hidden then anyway)
    HGDIOBJ of = SelectObject(dc, g_fontBold);
    RECT t = r;
    DrawTextW(dc, g_npTitle.c_str(), -1, &t, f | DT_CALCRECT);
    t = { r.left, r.top, std::min(t.right, r.right), r.bottom };
    SetTextColor(dc, kText);
    DrawTextW(dc, g_npTitle.c_str(), -1, &t, f);
    if (!g_npSub.empty() && t.right + S(12) < r.right) {
        RECT s = { t.right + S(12), r.top, r.right, r.bottom };
        SelectObject(dc, g_font);
        SetTextColor(dc, kDim);
        DrawTextW(dc, g_npSub.c_str(), -1, &s, f);
    }
    SelectObject(dc, of);
}

// Hover highlight for the owner-drawn buttons.
static LRESULT CALLBACK ButtonProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_MOUSEMOVE && g_hotButton != h) {
        HWND old = g_hotButton;
        g_hotButton = h;
        if (old) InvalidateRect(old, nullptr, FALSE);
        InvalidateRect(h, nullptr, FALSE);
        TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
        TrackMouseEvent(&t);
    } else if (msg == WM_MOUSELEAVE && g_hotButton == h) {
        g_hotButton = nullptr;
        InvalidateRect(h, nullptr, FALSE);
    } else if (msg == WM_ERASEBKGND) {
        return 1;   // DrawButton paints every pixel; an erase first would flash the background
    }
    return DefSubclassProc(h, msg, wp, lp);
}

// Trackbars have no dark theme: draw a thin rounded channel (filled up to the thumb) and a round thumb.
static LRESULT DrawTrackbar(NMCUSTOMDRAW* cd) {
    if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
    if (cd->dwDrawStage != CDDS_ITEMPREPAINT) return CDRF_DODEFAULT;
    HDC dc = cd->hdc;
    if (cd->dwItemSpec == TBCD_CHANNEL) {
        RECT thumb;
        SendMessageW(cd->hdr.hwndFrom, TBM_GETTHUMBRECT, 0, (LPARAM)&thumb);
        RECT r = cd->rc, client;
        GetClientRect(cd->hdr.hwndFrom, &client);
        int cy = client.bottom / 2;   // the control's middle: the native channel sits a little high
        r.top = cy - S(2);
        r.bottom = r.top + S(4);
        // the native thumb is wider than our bar: trim the channel so its ends meet the bar at min/max
        int inset = std::max(0, (int)(thumb.right - thumb.left) / 2 - S(3));
        r.left += inset;
        r.right -= inset;
        RoundFill(dc, r, kTrack, kTrack, S(4));
        r.right = (thumb.left + thumb.right) / 2;
        COLORREF fill = cd->hdr.hwndFrom == g_vol && g_muted ? kDim : kAccent;   // muted: grey, not red
        if (r.right > r.left + 1) RoundFill(dc, r, fill, fill, S(4));
        return CDRF_SKIPDEFAULT;
    }
    if (cd->dwItemSpec == TBCD_THUMB) {
        RECT r = cd->rc, client;
        GetClientRect(cd->hdr.hwndFrom, &client);
        // a small upright bar, centred on the native thumb and on the channel
        int w = S(6), h = S(16);
        int x = (r.left + r.right - w) / 2, y = (client.bottom - h) / 2;
        FillSolid(dc, RECT{ x, y, x + w, y + h }, kText);   // a plain rectangle, by request
        return CDRF_SKIPDEFAULT;
    }
    return CDRF_DODEFAULT;
}

// Cover art (or a note placeholder) in `box`; `radius` > 0 rounds its corners into `bg` (artist circles).
static void DrawCover(HDC dc, const RECT& box, uint32_t track, bool big, int radius, COLORREF bg) {
    uint32_t key = track * 2 + (big ? 1 : 0);
    Thumb* th = FindThumb(key);
    HBITMAP bmp = th ? th->bmp : nullptr;
    if (!th) RequestThumb(key);

    FillSolid(dc, box, kEditBg);
    int sz = box.right - box.left;
    if (bmp) {
        BITMAP bm;
        GetObjectW(bmp, sizeof(bm), &bm);
        int bw = bm.bmWidth, bh = abs(bm.bmHeight), big1 = std::max(bw, bh);
        int w = big1 > sz ? bw * sz / big1 : bw, h = big1 > sz ? bh * sz / big1 : bh;   // shrink to fit, keep aspect
        HDC mem = CreateCompatibleDC(dc);
        HGDIOBJ old = SelectObject(mem, bmp);
        if (w == bw && h == bh) BitBlt(dc, box.left + (sz - w) / 2, box.top + (sz - h) / 2, w, h, mem, 0, 0, SRCCOPY);
        else {   // the now-playing cover uses the grid-sized thumbnail
            int om = SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchBlt(dc, box.left + (sz - w) / 2, box.top + (sz - h) / 2, w, h, mem, 0, 0, bw, bh, SRCCOPY);
            SetStretchBltMode(dc, om);
        }
        SelectObject(mem, old);
        DeleteDC(mem);
    } else {
        HGDIOBJ of = SelectObject(dc, big ? g_fontIconBig : g_fontIcon);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kDim);
        RECT b = box;
        DrawTextW(dc, L"", -1, &b, DT_CENTER | DT_VCENTER | DT_SINGLELINE);   // MDL2 Audio (note)
        SelectObject(dc, of);
    }
    RoundCorners(dc, box, radius, bg);
}

// Row cover in the song list's icon slot.
static void DrawThumb(HDC dc, int item, COLORREF bg) {
    RECT icon;
    if (!ListView_GetItemRect(g_list, item, &icon, LVIR_ICON)) return;
    int sz = ThumbSize();
    int x = icon.left + S(4), y = (icon.top + icon.bottom - sz) / 2;
    DrawCover(dc, RECT{ x, y, x + sz, y + sz }, g_view[item], false, 0, bg);
}

// Library grid cell: cover with two lines of text underneath. `cell` is the hover/selection
// pill area and also what clicks are tested against.
static bool GridCell(int item, RECT* cell, RECT* cover) {
    RECT icon;
    if (!ListView_GetItemRect(g_list, item, &icon, LVIR_ICON)) return false;
    int sz = CoverSize(), cx = (icon.left + icon.right) / 2;
    *cover = { cx - sz / 2, icon.top + S(8), cx - sz / 2 + sz, icon.top + S(8) + sz };
    *cell = { cover->left - S(8), cover->top - S(8), cover->right + S(8), cover->bottom + S(52) };
    return true;
}

// Our cells are bigger than the list's own hit areas. Icon view lays items out row by row on a fixed
// pitch, so only the cells around the slot under the pointer can hold it (runs on every mouse move).
static int GridAt(POINT pt) {
    int n = (int)g_gridView.size();
    RECT first, r, cell, cover;
    if (n == 0 || !ListView_GetItemRect(g_list, 0, &first, LVIR_ICON)) return -1;
    int cols = 1, dx = 1 << 20, dy = 1 << 20;   // pitch measured from the layout itself
    while (cols < n && ListView_GetItemRect(g_list, cols, &r, LVIR_ICON) && r.top == first.top) {
        if (cols == 1) dx = std::max(1, (int)(r.left - first.left));
        cols++;
    }
    if (cols < n && ListView_GetItemRect(g_list, cols, &r, LVIR_ICON)) dy = std::max(1, (int)(r.top - first.top));
    int col = (int)floorf((pt.x - first.left) / (float)dx), row = (int)floorf((pt.y - first.top) / (float)dy);
    for (int y = std::max(0, row - 1); y <= row + 1; y++)
        for (int x = std::max(0, col - 1); x <= std::min(cols - 1, col + 1); x++) {
            int i = y * cols + x;
            if (i < n && GridCell(i, &cell, &cover) && PtInRect(&cell, pt)) return i;
        }
    return -1;
}

// Album: square cover, name, artist. Artist: round picture (their first album's cover),
// name, album count; text centred under the circle.
static void DrawGridCell(HDC dc, int item, bool selected, bool hot) {
    RECT cell, cover;
    if (item >= (int)g_gridView.size() || !GridCell(item, &cell, &cover)) return;
    bool artist = g_libTab == TAB_ARTISTS;
    const wchar_t *line1, *line2, *glyph = L"";   // MDL2 Audio note: cover when there is no track to show
    wchar_t count[64];
    int32_t coverTrack = -1;
    if (artist) {
        const Artist& ar = g_artists[g_gridView[item]];
        line1 = ar.name.c_str();
        swprintf(count, 64, L"%zu album%s", ar.albums.size(), Plural(ar.albums.size()));
        line2 = count;
        coverTrack = (int32_t)g_albums[ar.albums.front()].tracks.front();
    } else if (g_libTab == TAB_PLAYLISTS && g_gridView[item] == kNewTile) {
        line1 = L"New playlist";
        line2 = L"";
        glyph = L"";   // MDL2 Add
    } else if (g_libTab == TAB_PLAYLISTS) {
        const Playlist& pl = g_playlists[g_gridView[item]];
        line1 = pl.name.c_str();
        swprintf(count, 64, L"%zu song%s", pl.paths.size(), Plural(pl.paths.size()));
        line2 = count;
        for (size_t e = 0; e < pl.paths.size() && coverTrack < 0; e++) coverTrack = FindTrack(pl.paths[e]);
    } else {
        const Album& a = g_albums[g_gridView[item]];
        line1 = a.name.c_str();
        line2 = a.artist.c_str();
        coverTrack = (int32_t)a.tracks.front();
    }
    COLORREF bg = selected ? kRowSel : hot ? kRowHot : kBg;
    if (bg != kBg) RoundFill(dc, cell, bg, bg, S(16));
    int sz = cover.right - cover.left;
    if (coverTrack >= 0) {
        DrawCover(dc, cover, (uint32_t)coverTrack, true, artist ? sz : 0, bg);
    } else {
        FillSolid(dc, cover, kEditBg);
        HGDIOBJ og = SelectObject(dc, g_fontIconBig);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kDim);
        DrawTextW(dc, glyph, -1, &cover, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, og);
    }
    SetBkMode(dc, TRANSPARENT);
    UINT align = (artist ? DT_CENTER : DT_LEFT) | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX;
    RECT t = { cover.left, cover.bottom + S(8), cover.right, cover.bottom + S(28) };
    HGDIOBJ of = SelectObject(dc, g_fontBold);
    SetTextColor(dc, kText);
    DrawTextW(dc, line1, -1, &t, align);
    OffsetRect(&t, 0, S(20));
    SelectObject(dc, g_font);
    SetTextColor(dc, kDim);
    DrawTextW(dc, line2, -1, &t, align);
    SelectObject(dc, of);
}

// ---------------------------------------------------------------------------
// Popup menu drawn by us (settings, sort). Native menus can't drop the hover highlight on a
// disabled line, and owner-drawing one item turns the whole native menu light.
// Behaves like a menu: a click anywhere else in Bagel closes it (and is swallowed, by the modal
// loop), switching apps closes it, Esc closes, arrows + Enter pick. The main window keeps
// activation, so its title bar doesn't dim. (Mouse capture isn't used: without a button held down
// it doesn't reliably redirect clicks on other windows.)
// ---------------------------------------------------------------------------
// PI_DROPDOWN opens/closes the `child` rows under it in place (opening one closes any other).
enum { PI_ITEM, PI_HEADER, PI_DROPDOWN, PI_SEPARATOR, PI_SWITCH };   // separator: a thin line between groups
// PI_SWITCH: a two-part pill, `text` | `sub`; `checked` = the right half is on. Picking a half keeps the
// popup open and posts WM_COMMAND `id` with lParam 0/1 to the main window.
struct PopupItem {
    int id;
    std::wstring text;
    int kind = PI_ITEM;
    bool checked = false;   // accent dot in the left column
    bool enabled = true;
    bool child = false;     // hidden until the dropdown above it is opened
    int32_t track = -1;     // song row: cover, `text` as title, `sub` as the dim second line
    std::wstring sub;
    bool editable = false;  // song row with a drag handle (reorder) and a × on hover (drop it); the caller
                            // reads the edited rows back from g_popItems
    int slide = 0, slideX = 0;   // drawn this many px off its slot; eases to 0 (rows gliding into place)
    bool title = false;     // header drawn as a section title (bold, bright) over the headers below it
};
static std::vector<PopupItem> g_popItems;
static std::vector<RECT> g_popRects;
static HWND g_popWnd;                   // the open popup, so arriving covers can repaint it
static int g_popHot = -1, g_popResult = 0, g_popW = 0;
static int g_popDrag = -1;              // editable row being dragged by its handle
static HWND g_popFloat;                 // the dragged row, in its own window so it can leave the popup
static POINT g_popGrab, g_popDragPos;   // pointer minus the row's corner at the press; the row's corner
                                        // (both in popup client coordinates)
enum { IDT_POP_FG = 1, IDT_POP_SLIDE = 2 };
static bool g_popCheckCol = false, g_popGrowUp = false;
static bool g_popCapture = false;      // key-capture popup: the next key (not a modifier) closes it...
static UINT g_popKey = 0;              // ...and lands here (VK_ESCAPE = cancelled)
static int g_popOpen = -1;               // index of the open dropdown, or -1
static int g_popScroll = 0, g_popMaxH = 0;   // a popup taller than g_popMaxH scrolls (wheel); rows are
static int g_popContentH = 0;                // laid out g_popScroll px up, so their rects stay client coords

// A child row is shown while the dropdown it sits under is open.
static bool PopShown(int i) {
    if (!g_popItems[i].child) return true;
    while (i > 0 && g_popItems[i].kind != PI_DROPDOWN) i--;
    return i == g_popOpen;
}

static bool PopSelectable(int i) {
    const PopupItem& it = g_popItems[i];
    return it.kind != PI_HEADER && it.kind != PI_SEPARATOR && it.enabled && PopShown(i);
}

// Stacks the visible rows (closed children get empty rects), scrolled up by g_popScroll, and returns
// the popup height: the content's, capped at g_popMaxH (the rest scrolls).
static int PopLayout() {
    int y = S(6) - g_popScroll;
    g_popRects.clear();
    for (int i = 0; i < (int)g_popItems.size(); i++) {
        const PopupItem& it = g_popItems[i];
        int rowH = !PopShown(i) ? 0 : it.kind == PI_HEADER ? S(28) : it.kind == PI_SEPARATOR ? S(13)
                 : it.track >= 0 ? S(48) : it.kind == PI_SWITCH ? S(38) : S(32);
        g_popRects.push_back(RECT{ 0, y, g_popW, y + rowH });
        y += rowH;
    }
    g_popContentH = y + S(6) + g_popScroll;
    int h = g_popMaxH > 0 ? std::min(g_popContentH, g_popMaxH) : g_popContentH;
    int maxScroll = std::max(0, g_popContentH - h);
    if (g_popScroll > maxScroll) {   // content shrank (a row removed): pull back and lay out again
        g_popScroll = maxScroll;
        return PopLayout();
    }
    return h;
}

// Hot row = the one under the pointer (after scrolling moved the rows under it).
static void PopHotFromCursor(HWND h) {
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(h, &pt);
    RECT rc;
    GetClientRect(h, &rc);
    int hot = -1;
    if (PtInRect(&rc, pt))
        for (size_t i = 0; i < g_popRects.size(); i++)
            if (PtInRect(&g_popRects[i], pt) && PopSelectable((int)i)) hot = (int)i;
    g_popHot = hot;
}

// Re-stacks after rows open/close or go away; the popup grows/shrinks away from its button.
static void PopResize(HWND h) {
    RECT wr;
    GetWindowRect(h, &wr);
    int ph = PopLayout();
    SetWindowPos(h, nullptr, wr.left, g_popGrowUp ? wr.bottom - ph : wr.top, g_popW, ph,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(h, nullptr, FALSE);
}

static void PopToggle(HWND h, int i) {
    g_popOpen = g_popOpen == i ? -1 : i;
    PopResize(h);
}

// An editable song row's × (drawn only while the row is hot) and drag handle (always drawn).
static RECT PopHandleRect(const RECT& r) { return RECT{ r.right - S(38), r.top, r.right - S(8), r.bottom }; }
static RECT PopRemoveRect(const RECT& r) { return RECT{ r.right - S(68), r.top, r.right - S(40), r.bottom }; }

static bool PopInHandle(int i, POINT pt) {
    if (i < 0 || !g_popItems[i].editable) return false;
    RECT hr = PopHandleRect(g_popRects[i]);
    return PtInRect(&hr, pt) != 0;
}

// While dragging: the dragged row floats under the pointer in g_popFloat (kept within one row's height
// of the song rows), and once its middle is over another row's slot it takes that slot. The rows it
// passes move one slot over but get a `slide` that keeps them where they were drawn, which
// IDT_POP_SLIDE eases back to 0, so they glide aside. All song rows are the same height, so the rects
// stay put and only the items move.
static void PopDragTo(HWND h, POINT pt) {
    int first = -1, last = -1;
    for (size_t i = 0; i < g_popItems.size(); i++)
        if (g_popItems[i].editable) { if (first < 0) first = (int)i; last = (int)i; }
    int rowH = g_popRects[first].bottom - g_popRects[first].top, top0 = g_popRects[first].top;
    g_popDragPos = { std::clamp<int>(pt.x - g_popGrab.x, -rowH, rowH),
                     std::clamp<int>(pt.y - g_popGrab.y, top0 - rowH, g_popRects[last].top + rowH) };
    POINT org = g_popDragPos;
    ClientToScreen(h, &org);
    SetWindowPos(g_popFloat, nullptr, org.x, org.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    int mid = g_popDragPos.y + rowH / 2 - top0;
    int target = std::clamp<int>(first + (mid < 0 ? -1 : mid / rowH), first, last);
    if (target == g_popDrag) return;
    int dir = target > g_popDrag ? 1 : -1;   // rows between shift the other way, by one slot
    for (int i = g_popDrag + dir; i != target + dir; i += dir) g_popItems[i].slide += dir * rowH;
    PopupItem moved = std::move(g_popItems[g_popDrag]);
    g_popItems.erase(g_popItems.begin() + g_popDrag);
    g_popItems.insert(g_popItems.begin() + target, std::move(moved));
    g_popDrag = g_popHot = target;
    SetTimer(h, IDT_POP_SLIDE, 10, nullptr);
    InvalidateRect(h, nullptr, FALSE);
}

// One easing step for the sliding rows; stops the timer once they've all settled.
static void PopSlideStep(HWND h) {
    bool moving = false;
    for (int i = 0; i < (int)g_popItems.size(); i++) {
        PopupItem& it = g_popItems[i];
        if (i == g_popDrag) continue;
        it.slide = it.slide * 2 / 3;   // truncates toward 0, so it always arrives
        it.slideX = it.slideX * 2 / 3;
        moving |= it.slide || it.slideX;
    }
    if (!moving) KillTimer(h, IDT_POP_SLIDE);
    InvalidateRect(h, nullptr, FALSE);
}

// A rounded, non-activating popup window, shown. The owner keeps the floating row above the popup.
static HWND PopCreate(int x, int y, int w, int h, HWND owner) {
    HWND p = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"BagelPopup", L"",
                             WS_POPUP, x, y, w, h, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!p) return nullptr;
    int corners = 2;                       // DWMWCP_ROUND
    COLORREF border = RGB(40, 40, 40);
    DwmSetWindowAttribute(p, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corners, sizeof(corners));
    DwmSetWindowAttribute(p, 34 /* DWMWA_BORDER_COLOR */, &border, sizeof(border));
    ShowWindow(p, SW_SHOWNA);
    return p;
}

// Which half of a PI_SWITCH row the cursor is over (true = right).
static bool PopSwitchRight(HWND h, const RECT& r) {
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(h, &pt);
    return pt.x >= (r.left + r.right) / 2;
}

static void PopPick(HWND h, int i) {
    if (g_popItems[i].kind == PI_DROPDOWN) { PopToggle(h, i); return; }
    if (g_popItems[i].kind == PI_SWITCH) {   // click: the half under the cursor; Enter: the other half
        PopupItem& it = g_popItems[i];
        bool right = GetKeyState(VK_RETURN) < 0 ? !it.checked : PopSwitchRight(h, g_popRects[i]);
        if (right != it.checked) {
            it.checked = right;
            PostMessageW(g_hwnd, WM_COMMAND, it.id, right);
            InvalidateRect(h, nullptr, FALSE);
        }
        return;
    }
    g_popResult = g_popItems[i].id;
    DestroyWindow(h);
}

static void PopMoveHot(HWND h, int dir) {
    int n = (int)g_popItems.size();
    for (int step = 1; step <= n; step++) {
        int i = ((g_popHot < 0 ? (dir > 0 ? -1 : 0) : g_popHot) + dir * step + n * 2) % n;
        if (PopSelectable(i)) { g_popHot = i; InvalidateRect(h, nullptr, FALSE); return; }
    }
}

static LRESULT CALLBACK PopupProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC wdc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC dc = CreateCompatibleDC(wdc);   // double-buffered: hover changes repaint the whole popup
        HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(dc, bmp);
        FillSolid(dc, rc, kEditBg);
        HGDIOBJ of = SelectObject(dc, g_font);
        SetBkMode(dc, TRANSPARENT);
        int padL = g_popCheckCol ? S(32) : S(16);
        // the floating window draws just the dragged row; the popup leaves that row's slot empty and
        // draws the hot row last, so a row gliding back after a drop stays on top
        bool fl = h == g_popFloat;
        int n = (int)g_popItems.size(), lift = fl ? g_popDrag : g_popHot;
        for (int k = 0; k <= n; k++) {
            int i = k < n ? k : lift;
            if (k < n ? fl || i == lift : lift < 0) continue;
            if (!fl && i == g_popDrag) continue;
            const PopupItem& it = g_popItems[i];
            RECT r = g_popRects[i];
            if (r.bottom == r.top) continue;   // closed dropdown child
            if (fl) OffsetRect(&r, 0, -r.top);
            else OffsetRect(&r, it.slideX, it.slide);
            int indent = it.child ? S(16) : 0;
            if (it.kind == PI_SWITCH) {
                RECT track = { r.left + S(12), r.top + S(3), r.right - S(12), r.bottom - S(3) };
                int th = track.bottom - track.top, mid = (track.left + track.right) / 2;
                RoundFill(dc, track, RGB(26, 26, 26), RGB(26, 26, 26), th);
                RECT on = it.checked ? RECT{ mid, track.top, track.right, track.bottom }
                                     : RECT{ track.left, track.top, mid, track.bottom };
                InflateRect(&on, -S(3), -S(3));
                RoundFill(dc, on, kButtonDown, kButtonDown, on.bottom - on.top);
                bool hotRight = i == g_popHot && PopSwitchRight(h, r);
                for (int half = 0; half < 2; half++) {
                    RECT t = half ? RECT{ mid, track.top, track.right, track.bottom } : RECT{ track.left, track.top, mid, track.bottom };
                    bool lit = half == (int)it.checked || (i == g_popHot && half == (int)hotRight);
                    SetTextColor(dc, lit ? kText : kDim);
                    DrawTextW(dc, (half ? it.sub : it.text).c_str(), -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }
                continue;
            }
            if (i == g_popHot) {
                RECT pill = { r.left + S(4), r.top + S(1), r.right - S(4), r.bottom - S(1) };
                RoundFill(dc, pill, kButtonHot, kButtonHot, S(10));
            }
            if (it.checked) {   // a small accent diamond
                float rad = S(4) + 0.5f, cx = S(16) + indent + 0.5f, cy = (r.top + r.bottom) / 2 + 0.5f;
                Gdiplus::Graphics g(dc);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
                Gdiplus::SolidBrush br(Gdiplus::Color(255, GetRValue(kAccent), GetGValue(kAccent), GetBValue(kAccent)));
                Gdiplus::PointF pts[4] = { { cx, cy - rad }, { cx + rad, cy }, { cx, cy + rad }, { cx - rad, cy } };
                g.FillPolygon(&br, pts, 4);
            }
            if (it.track >= 0) {   // song row: cover, title over a dim artist line, × while hot
                bool hot = i == g_popHot;
                int sz = ThumbSize(), x = r.left + S(12), y = (r.top + r.bottom - sz) / 2;
                if (it.editable) {   // drag handle: three lines (MDL2 GlobalNavButton)
                    RECT hr = PopHandleRect(r);
                    SelectObject(dc, g_fontIcon);
                    SetTextColor(dc, i == g_popDrag ? kText : kDim);
                    DrawTextW(dc, L"", 1, &hr, DT_VCENTER | DT_SINGLELINE | DT_CENTER);
                    SelectObject(dc, g_font);
                }
                DrawCover(dc, RECT{ x, y, x + sz, y + sz }, (uint32_t)it.track, false, 0, hot ? kButtonHot : kEditBg);
                // text stops before the handle, and before the × too while it shows
                int right = r.right - (!it.editable ? S(16) : hot ? S(72) : S(44)), mid = (r.top + r.bottom) / 2;
                RECT t1 = { x + sz + S(12), r.top + S(5), right, mid + S(1) };
                RECT t2 = { t1.left, mid + S(1), right, r.bottom - S(5) };
                UINT f = DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX;
                SelectObject(dc, g_font);
                SetTextColor(dc, kText);
                DrawTextW(dc, it.text.c_str(), -1, &t1, f | DT_BOTTOM);
                SetTextColor(dc, kDim);
                DrawTextW(dc, it.sub.c_str(), -1, &t2, f | DT_TOP);
                if (it.editable && hot) {
                    RECT xr = PopRemoveRect(r);
                    SelectObject(dc, g_fontIcon);
                    DrawTextW(dc, L"", 1, &xr, DT_VCENTER | DT_SINGLELINE | DT_CENTER);   // MDL2 Cancel
                    SelectObject(dc, g_font);
                }
                continue;
            }
            if (it.kind == PI_SEPARATOR) {
                int y = (r.top + r.bottom) / 2;
                FillSolid(dc, RECT{ r.left + S(16), y, r.right - S(16), y + std::max(1, S(1)) }, RGB(52, 52, 52));
                continue;
            }
            SetTextColor(dc, it.title || (it.kind != PI_HEADER && it.enabled) ? kText : kDim);
            RECT t = { r.left + padL + indent, r.top, r.right - S(16), r.bottom };
            if (it.title) SelectObject(dc, g_fontBold);
            DrawTextW(dc, it.text.c_str(), -1, &t, DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            if (it.title) SelectObject(dc, g_font);
            if (it.kind == PI_DROPDOWN) {   // chevron: down when closed, up when open
                SelectObject(dc, g_fontIcon);
                SetTextColor(dc, kDim);
                RECT c = { r.right - S(36), r.top, r.right - S(14), r.bottom };
                DrawTextW(dc, g_popOpen == (int)i ? L"" : L"", 1, &c, DT_VCENTER | DT_SINGLELINE | DT_CENTER);
                SelectObject(dc, g_font);
            }
        }
        if (!fl && g_popContentH > rc.bottom) {   // slim scroll thumb, like the song list's
            int track = rc.bottom - S(12), th = std::max<int>(S(24), track * rc.bottom / g_popContentH);
            int ty = S(6) + (track - th) * g_popScroll / std::max<int>(1, g_popContentH - rc.bottom);
            RoundFill(dc, RECT{ rc.right - S(6), ty, rc.right - S(3), ty + th }, RGB(72, 72, 72), RGB(72, 72, 72), S(3));
        }
        BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, of);
        SelectObject(dc, ob);
        DeleteObject(bmp);
        DeleteDC(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (g_popDrag >= 0) { PopDragTo(h, pt); return 0; }
        int hot = -1;
        for (size_t i = 0; i < g_popRects.size(); i++)
            if (PtInRect(&g_popRects[i], pt) && PopSelectable((int)i)) hot = (int)i;
        if (hot != g_popHot || (hot >= 0 && g_popItems[hot].kind == PI_SWITCH)) { g_popHot = hot; InvalidateRect(h, nullptr, FALSE); }
        TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
        TrackMouseEvent(&t);
        return 0;
    }
    case WM_MOUSEWHEEL: {   // forwarded by ShowPopup's loop (the popup never has focus)
        if (g_popDrag >= 0 || g_popContentH <= g_popMaxH) return 0;
        int before = g_popScroll;
        g_popScroll -= GET_WHEEL_DELTA_WPARAM(wp) * S(48) * 2 / WHEEL_DELTA;   // two song rows a notch
        g_popScroll = std::clamp(g_popScroll, 0, g_popContentH - g_popMaxH);
        if (g_popScroll == before) return 0;
        PopLayout();
        PopHotFromCursor(h);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (g_popHot >= 0 && g_popDrag < 0) { g_popHot = -1; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_TIMER: {   // user switched to another app (clicks there never reach our loop)
        if (wp == IDT_POP_SLIDE) { PopSlideStep(h); return 0; }
        HWND fg = GetForegroundWindow();
        if (fg != g_hwnd && fg != h) DestroyWindow(h);
        return 0;
    }
    case WM_MOUSEACTIVATE:   // clicking a dropdown keeps the popup open; don't let it take activation
        return MA_NOACTIVATE;
    case WM_DESTROY:   // the float goes first when the popup closes mid-drag (Esc, app switch, rescan)
        if (h == g_popFloat) { g_popFloat = nullptr; g_popDrag = -1; }
        return 0;
    case WM_LBUTTONDOWN: {   // pressing a drag handle starts a reorder; capture keeps it going outside
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (PopInHandle(g_popHot, pt)) {
            g_popDrag = g_popHot;
            PopupItem& it = g_popItems[g_popDrag];
            const RECT& r = g_popRects[g_popDrag];
            g_popDragPos = { it.slideX, r.top + it.slide };
            g_popGrab = { pt.x - g_popDragPos.x, pt.y - g_popDragPos.y };
            it.slide = it.slideX = 0;
            POINT org = g_popDragPos;
            ClientToScreen(h, &org);
            g_popFloat = PopCreate(org.x, org.y, g_popW, r.bottom - r.top, h);
            SetCapture(h);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CAPTURECHANGED:   // drop (or capture lost): the row glides from the pointer into its slot
        if (g_popDrag >= 0) {
            PopupItem& it = g_popItems[g_popDrag];
            it.slide = g_popDragPos.y - g_popRects[g_popDrag].top;
            it.slideX = g_popDragPos.x;
            g_popDrag = -1;
            DestroyWindow(g_popFloat);
            g_popFloat = nullptr;
            SetTimer(h, IDT_POP_SLIDE, 10, nullptr);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        if (g_popDrag >= 0) { ReleaseCapture(); return 0; }   // drop: the order is already in g_popItems
        if (g_popHot < 0) return 0;
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        RECT xr = PopRemoveRect(g_popRects[g_popHot]);
        if (g_popItems[g_popHot].editable && PtInRect(&xr, pt)) {   // × : drop the row, keep the popup open
            g_popItems.erase(g_popItems.begin() + g_popHot);
            g_popHot = -1;
            bool anySongs = false;
            for (auto& it : g_popItems) anySongs |= it.editable;
            if (!anySongs) { DestroyWindow(h); return 0; }
            PopResize(h);
            return 0;
        }
        PopPick(h, g_popHot);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) DestroyWindow(h);
        else if (wp == VK_DOWN) PopMoveHot(h, +1);
        else if (wp == VK_UP) PopMoveHot(h, -1);
        else if (wp == VK_RETURN && g_popHot >= 0) PopPick(h, g_popHot);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Shows the popup and returns the picked id (0 = dismissed). Placement: right-aligned below
// `anchor` (flips up if there's no room), right-aligned above it, or at the mouse pointer.
enum { POP_BELOW, POP_ABOVE, POP_AT_CURSOR };
static int ShowPopup(HWND anchor, std::vector<PopupItem> items, bool checkColumn, int place = POP_BELOW) {
    g_popItems = std::move(items);
    g_popCheckCol = checkColumn;
    g_popHot = g_popDrag = -1;
    g_popResult = 0;
    g_popOpen = -1;
    g_popScroll = g_popMaxH = 0;

    // size: widest text + paddings (children are indented, dropdowns have a chevron); song rows get a
    // fixed comfortable width and ellipsize
    HDC sdc = GetDC(g_hwnd);
    HGDIOBJ of = SelectObject(sdc, g_font);
    int textW = 0;
    bool songs = false;
    for (auto& it : g_popItems) {
        SIZE sz;
        GetTextExtentPoint32W(sdc, it.text.c_str(), (int)it.text.size(), &sz);
        textW = std::max<int>(textW, sz.cx + (it.child ? S(16) : 0) + (it.kind == PI_DROPDOWN ? S(24) : 0));
        if (it.kind == PI_SWITCH) {   // both halves as wide as the wider label, plus padding
            SIZE s2;
            GetTextExtentPoint32W(sdc, it.sub.c_str(), (int)it.sub.size(), &s2);
            textW = std::max<int>(textW, 2 * (std::max(sz.cx, s2.cx) + S(24)) - S(28));
        }
        songs |= it.track >= 0;
    }
    SelectObject(sdc, of);
    ReleaseDC(g_hwnd, sdc);
    int w = g_popW = songs ? S(340) : std::clamp(textW + (checkColumn ? S(32) : S(16)) + S(28), S(170), S(380));
    int h = PopLayout();

    RECT ar;
    if (place == POP_AT_CURSOR) {
        POINT pt;
        GetCursorPos(&pt);
        ar = { pt.x, pt.y, pt.x, pt.y };
    } else {
        GetWindowRect(anchor, &ar);
    }
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromRect(&ar, MONITOR_DEFAULTTONEAREST), &mi);
    // taller than the room it gets (or than S(560)): cap it and let the rest scroll
    int above = ar.top - S(6) - mi.rcWork.top, below = mi.rcWork.bottom - ar.bottom - S(6);
    int room = place == POP_ABOVE ? above : place == POP_BELOW ? std::max(above, below)
             : (int)(mi.rcWork.bottom - mi.rcWork.top);
    g_popMaxH = std::min(room, S(560));
    h = PopLayout();
    int x, top;
    if (place == POP_AT_CURSOR) {   // top-left at the pointer, kept on screen
        x = std::min<int>(ar.left, mi.rcWork.right - w);
        top = ar.top + h > mi.rcWork.bottom ? ar.top - h : ar.top;
    } else {
        x = std::max<int>(mi.rcWork.left, ar.right - w);
        top = place == POP_ABOVE ? ar.top - S(6) - h : ar.bottom + S(6);
        if (place == POP_BELOW && top + h > mi.rcWork.bottom) top = ar.top - S(6) - h;   // no room below
        if (top < mi.rcWork.top) top = ar.bottom + S(6);                                   // no room above
    }
    g_popGrowUp = top < ar.top;

    HWND p = PopCreate(x, top, w, h, g_hwnd);
    if (!p) return 0;
    SetTimer(p, IDT_POP_FG, 100, nullptr);
    g_popWnd = p;

    // modal loop, like TrackPopupMenu: keys go to the popup (it never takes focus), and a button
    // press on any other Bagel window closes it without reaching that window
    MSG msg;
    while (IsWindow(p)) {
        if (GetMessageW(&msg, nullptr, 0, 0) <= 0) { PostQuitMessage((int)msg.wParam); break; }
        switch (msg.message) {
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_LBUTTONDBLCLK:
        case WM_NCLBUTTONDOWN: case WM_NCRBUTTONDOWN:
            if (msg.hwnd != p) { DestroyWindow(p); continue; }
            break;
        case WM_KEYDOWN: case WM_SYSKEYDOWN:
            if (g_popCapture) {
                UINT vk = (UINT)msg.wParam;
                bool mod = vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN;
                if (!mod) { g_popKey = vk; DestroyWindow(p); }
                continue;
            }
            SendMessageW(p, WM_KEYDOWN, msg.wParam, msg.lParam);
            continue;
        case WM_MOUSEWHEEL:   // goes to the focus window; the popup scrolls instead
            SendMessageW(p, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
            continue;
        case WM_CHAR: case WM_SYSCHAR: case WM_KEYUP: case WM_SYSKEYUP:
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_popWnd = nullptr;
    return g_popResult;
}

// The queue after the popup: `rows` are the original indices of the shown entries left, in their new
// order (dragged rows moved, × rows gone); entries past the first `shown` keep their place behind
// them. A song ending while the popup was open played (and dropped) entries off the front, leaving
// `now` of them. `play` gets the new position of entry `pick` (-1: none, or it already played).
static std::vector<std::wstring> ReorderQueue(std::vector<std::wstring> before, size_t now,
                                              const std::vector<size_t>& rows, size_t shown, int pick, int* play) {
    size_t gone = before.size() - now;
    std::vector<std::wstring> next;
    *play = -1;
    for (size_t i : rows) {
        if (i < gone) continue;
        if ((int)i == pick) *play = (int)next.size();
        next.push_back(std::move(before[i]));
    }
    for (size_t i = std::max(shown, gone); i < before.size(); i++) next.push_back(std::move(before[i]));
    return next;
}

// A cover / title / artist row for the queue popup.
static PopupItem SongItem(int id, int32_t t) {
    PopupItem it = { id, L"" };
    wchar_t buf[260];
    DisplayTitle(t, buf, 260);
    it.text = buf;
    DisplaySub(t, buf, 260);
    it.sub = buf;
    it.track = t;
    return it;
}

// Queue button: the songs Next plays before the list carries on, as cover / title / artist rows.
// Clicking one plays it now, its handle drags it to a new place, its × takes it off the queue.
// With autoplay on, the songs it will play once the list ends follow (clicking one plays it now).
static void ShowQueueMenu() {
    const size_t shown = 8;   // queued rows shown (dragging doesn't scroll the popup); the rest are "N more"
    EnsureAutoplay();
    bool autoRows = g_autoplay && g_loop != LOOP_LIST && !g_auto.empty();   // a looping list never ends
    std::vector<PopupItem> items;
    items.push_back({ 0, g_queue.empty() && !autoRows ? L"Queue is empty" : L"Next:", PI_HEADER });
    items.back().title = g_queue.size() || autoRows;   // "Next:" heads both sections below
    if (!g_queue.empty()) items.push_back({ 0, L"Queued", PI_HEADER });
    for (size_t i = 0; i < g_queue.size() && i < shown; i++) {
        int32_t t = FindTrack(g_queue[i]);
        if (t < 0) continue;   // file gone since it was queued; Next skips it too
        items.push_back(SongItem(IDM_QUEUE_BASE + (int)i, t));
        items.back().editable = true;
    }
    if (g_queue.size() > shown)
        items.push_back({ 0, L"and " + Num(g_queue.size() - shown) + L" more", PI_HEADER });
    if (!g_queue.empty()) items.push_back({ IDM_QUEUE_CLEAR, L"Clear queue" });
    if (!g_queue.empty() && autoRows) items.push_back({ 0, L"", PI_SEPARATOR });   // queued | autoplay
    std::vector<std::wstring> autoBefore = g_auto;   // the autoplay row ids index this
    if (autoRows) {
        items.push_back({ 0, L"Autoplay", PI_HEADER });
        for (size_t i = 0; i < g_auto.size(); i++) {   // all kAutoCount picks; the popup scrolls
            int32_t t = FindTrack(g_auto[i]);
            if (t >= 0) items.push_back(SongItem(IDM_AUTO_BASE + (int)i, t));
        }
    }
    std::vector<std::wstring> before = g_queue;   // the queue row ids index this
    int pick = ShowPopup(g_queueBtn, std::move(items), false, POP_ABOVE);

    std::vector<size_t> rows;   // the song rows left, in their new order
    for (const PopupItem& it : g_popItems)
        if (it.editable) rows.push_back((size_t)(it.id - IDM_QUEUE_BASE));
    int play;
    bool queuePick = pick >= IDM_QUEUE_BASE && pick < IDM_AUTO_BASE;
    g_queue = ReorderQueue(std::move(before), g_queue.size(), rows, shown, queuePick ? pick - IDM_QUEUE_BASE : -1, &play);
    if (pick == IDM_QUEUE_CLEAR) g_queue.clear();
    else if (play >= 0) PlayQueued((size_t)play);
    else if (pick >= IDM_AUTO_BASE && pick - IDM_AUTO_BASE < (int)autoBefore.size()) PlayAutoplay(&autoBefore[pick - IDM_AUTO_BASE]);
}

// ---- full view ----
// The big cover is loaded at full size by ThumbThread under its own key (kFullArtFlag | track), kept in
// one slot outside the thumbnail cache and dropped when the track changes or the view closes. Until it
// arrives the grid-sized thumbnail is stretched up.
static const uint32_t kFullArtFlag = 0x80000000u;
static HBITMAP g_fullArt;
static int32_t g_fullArtTrack = -1;
static LONG g_fullArtGen = -1;

static void DropFullArt() {
    if (g_fullArt) DeleteObject(g_fullArt);
    g_fullArt = nullptr;
    g_fullArtTrack = -1;
}

static void RequestFullArt() {
    if (g_cur < 0 || (g_fullArtTrack == g_cur && g_fullArtGen == g_libGen)) return;
    DropFullArt();
    g_fullArtTrack = g_cur;
    g_fullArtGen = g_libGen;
    EnterCriticalSection(&g_thumbLock);
    g_thumbQueue.push_back({ kFullArtFlag | (uint32_t)g_cur, g_libGen, S(640), g_lib->Path(g_cur) });   // last in: served first
    LeaveCriticalSection(&g_thumbLock);
    SetEvent(g_thumbWake);
}

// `bmp` scaled (up or down) to fit `box`, centred, aspect kept.
static void StretchFit(HDC dc, const RECT& box, HBITMAP bmp) {
    BITMAP bm;
    if (!GetObjectW(bmp, sizeof(bm), &bm)) return;
    int bw = bm.bmWidth, bh = abs(bm.bmHeight), bx = box.right - box.left, by = box.bottom - box.top;
    if (bw <= 0 || bh <= 0) return;
    int w = bx, h = MulDiv(bh, bx, bw);
    if (h > by) { h = by; w = MulDiv(bw, by, bh); }
    HDC mem = CreateCompatibleDC(dc);
    HGDIOBJ old = SelectObject(mem, bmp);
    int om = SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchBlt(dc, box.left + (bx - w) / 2, box.top + (by - h) / 2, w, h, mem, 0, 0, bw, bh, SRCCOPY);
    SetStretchBltMode(dc, om);
    SelectObject(mem, old);
    DeleteDC(mem);
}

// The main window's part of the full view: cover, then the title and a dim artist line under it.
static void PaintFullView(HDC wdc) {
    RECT a = g_fullArea;
    int aw = a.right - a.left, ah = a.bottom - a.top;
    if (aw <= 0 || ah <= 0) return;
    HDC dc = CreateCompatibleDC(wdc);   // drawn off-screen: the cover would flash through the background fill
    HBITMAP bmp = CreateCompatibleBitmap(wdc, aw, ah);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    SetViewportOrgEx(dc, -a.left, -a.top, nullptr);
    FillSolid(dc, a, kBg);
    HBITMAP art = nullptr;
    if (g_cur >= 0) {
        RequestFullArt();
        if (g_fullArt && g_fullArtTrack == g_cur) art = g_fullArt;
        else {
            Thumb* th = FindThumb((uint32_t)g_cur * 2 + 1);
            if (!th) RequestThumb((uint32_t)g_cur * 2 + 1);
            else art = th->bmp;
        }
    }
    if (art) StretchFit(dc, g_fullCover, art);
    else {   // no art (or nothing playing): a note on a dark square
        FillSolid(dc, g_fullCover, kEditBg);
        HGDIOBJ of = SelectObject(dc, g_fontIconBig);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kDim);
        RECT b = g_fullCover;
        DrawTextW(dc, L"", -1, &b, DT_CENTER | DT_VCENTER | DT_SINGLELINE);   // MDL2 Audio (note)
        SelectObject(dc, of);
    }
    SetBkMode(dc, TRANSPARENT);
    UINT f = DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX | DT_VCENTER;
    HGDIOBJ of = SelectObject(dc, g_fontTitle);
    SetTextColor(dc, kText);
    RECT t = g_fullTitle;
    DrawTextW(dc, g_npTitle.c_str(), -1, &t, f);
    SelectObject(dc, g_font);
    SetTextColor(dc, kDim);
    t = g_fullSub;
    DrawTextW(dc, g_npSub.c_str(), -1, &t, f);
    SelectObject(dc, of);
    SetViewportOrgEx(dc, 0, 0, nullptr);
    BitBlt(wdc, a.left, a.top, aw, ah, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

// Queue panel: "Up next" rows (click plays it now, × while hot removes it), then the autoplay picks
// (click plays it now), as in the queue popup but without dragging. Scrolls with the wheel.
enum { QP_HEADER, QP_QUEUED, QP_AUTO, QP_SEP };
struct QpRow { int kind; size_t index; int32_t track; int top, h; };   // header index: 0 "Next:", 1 queued, 2 autoplay
static std::vector<QpRow> g_qpRows;
static int g_qpTotal = 0, g_qpScroll = 0, g_qpHot = -1;

static void QpBuild() {
    g_qpRows.clear();
    int y = S(10);
    auto add = [&y](int kind, size_t i, int32_t t) {
        int h = kind == QP_SEP ? S(17) : kind != QP_HEADER ? S(52) : i == 0 ? S(34) : S(28);
        g_qpRows.push_back({ kind, i, t, y, h });
        y += h;
    };
    bool autoRows = g_autoplay && g_loop != LOOP_LIST && !g_auto.empty();   // a looping list never ends
    add(QP_HEADER, 0, -1);
    if (!g_queue.empty()) add(QP_HEADER, 1, -1);
    for (size_t i = 0; i < g_queue.size(); i++) {
        int32_t t = FindTrack(g_queue[i]);
        if (t >= 0) add(QP_QUEUED, i, t);
    }
    if (autoRows) {
        if (!g_queue.empty()) add(QP_SEP, 0, -1);
        add(QP_HEADER, 2, -1);
        for (size_t i = 0; i < g_auto.size(); i++) {
            int32_t t = FindTrack(g_auto[i]);
            if (t >= 0) add(QP_AUTO, i, t);
        }
    }
    g_qpTotal = y + S(10);
    RECT rc;
    GetClientRect(g_queuePanel, &rc);
    g_qpScroll = std::clamp(g_qpScroll, 0, std::max(0, g_qpTotal - (int)rc.bottom));
}

static RECT QpRowRect(const QpRow& row, const RECT& rc) {
    return RECT{ S(8), row.top - g_qpScroll, rc.right - S(8), row.top - g_qpScroll + row.h };
}
static RECT QpRemoveRect(const RECT& r) { return RECT{ r.right - S(40), r.top, r.right - S(8), r.bottom }; }

static int QpHit(POINT pt) {
    RECT rc;
    GetClientRect(g_queuePanel, &rc);
    for (size_t i = 0; i < g_qpRows.size(); i++) {
        RECT r = QpRowRect(g_qpRows[i], rc);
        if ((g_qpRows[i].kind == QP_QUEUED || g_qpRows[i].kind == QP_AUTO) && PtInRect(&r, pt)) return (int)i;
    }
    return -1;
}

static void RefreshQueuePanel() {
    if (!g_fullView) return;
    EnsureAutoplay();
    g_qpHot = -1;
    InvalidateRect(g_queuePanel, nullptr, FALSE);
}

static LRESULT CALLBACK QueueProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC wdc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC dc = CreateCompatibleDC(wdc);
        HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        FillSolid(dc, rc, kBg);
        RoundFill(dc, rc, kEditBg, kEditBg, S(16));
        QpBuild();
        IntersectClipRect(dc, 0, S(6), rc.right, rc.bottom - S(6));   // rows scroll under the rounded ends
        SetBkMode(dc, TRANSPARENT);
        HGDIOBJ of = SelectObject(dc, g_font);
        UINT f = DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX;
        for (size_t i = 0; i < g_qpRows.size(); i++) {
            const QpRow& row = g_qpRows[i];
            RECT r = QpRowRect(row, rc);
            if (r.bottom <= 0 || r.top >= rc.bottom) continue;
            if (row.kind == QP_SEP) {   // queued | autoplay
                int y = (r.top + r.bottom) / 2;
                FillSolid(dc, RECT{ r.left + S(8), y, r.right - S(8), y + std::max(1, S(1)) }, RGB(52, 52, 52));
                continue;
            }
            if (row.kind == QP_HEADER) {
                bool empty = row.index == 0 && g_qpRows.size() == 1;   // nothing queued or coming
                SelectObject(dc, row.index == 0 ? g_fontBold : g_font);
                SetTextColor(dc, row.index == 0 && !empty ? kText : kDim);
                const wchar_t* text = row.index == 1 ? L"Queued" : row.index == 2 ? L"Autoplay"
                                    : empty ? L"Queue is empty" : L"Next:";
                RECT t = { r.left + S(8), r.top, r.right - S(8), r.bottom };
                DrawTextW(dc, text, -1, &t, f | DT_VCENTER);
                continue;
            }
            bool hot = (int)i == g_qpHot;
            COLORREF bg = hot ? kButtonHot : kEditBg;
            if (hot) RoundFill(dc, r, bg, bg, S(10));
            int sz = S(40), x = r.left + S(8), y = (r.top + r.bottom - sz) / 2;
            DrawCover(dc, RECT{ x, y, x + sz, y + sz }, (uint32_t)row.track, false, 0, bg);
            bool removable = hot && row.kind == QP_QUEUED;
            int right = r.right - (removable ? S(44) : S(10)), mid = (r.top + r.bottom) / 2;
            wchar_t buf[260];
            RECT t1 = { x + sz + S(12), r.top + S(5), right, mid + S(1) };
            RECT t2 = { t1.left, mid + S(1), right, r.bottom - S(5) };
            SelectObject(dc, g_font);
            SetTextColor(dc, kText);
            DisplayTitle(row.track, buf, 260);
            DrawTextW(dc, buf, -1, &t1, f | DT_BOTTOM);
            SetTextColor(dc, kDim);
            DisplaySub(row.track, buf, 260);
            DrawTextW(dc, buf, -1, &t2, f | DT_TOP);
            if (removable) {
                RECT xr = QpRemoveRect(r);
                SelectObject(dc, g_fontIcon);
                DrawTextW(dc, L"", 1, &xr, DT_VCENTER | DT_SINGLELINE | DT_CENTER);   // MDL2 Cancel
            }
        }
        SelectClipRgn(dc, nullptr);
        if (g_qpTotal > rc.bottom) {   // slim scroll thumb
            int track = rc.bottom - 2 * S(10), th = std::max(S(32), MulDiv(track, rc.bottom, g_qpTotal));
            int ty = S(10) + MulDiv(track - th, g_qpScroll, g_qpTotal - rc.bottom), w = S(4);
            RoundFill(dc, RECT{ rc.right - S(4) - w, ty, rc.right - S(4), ty + th }, kTrack, kTrack, w);
        }
        SelectObject(dc, of);
        BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
        TrackMouseEvent(&t);
        int hit = QpHit(POINT{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) });
        if (hit != g_qpHot) { g_qpHot = hit; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE:
        if (g_qpHot >= 0) { g_qpHot = -1; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_LBUTTONDOWN: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = QpHit(pt);
        if (hit < 0) return 0;
        QpRow row = g_qpRows[hit];
        RECT rc;
        GetClientRect(h, &rc);
        RECT xr = QpRemoveRect(QpRowRect(row, rc));
        if (row.kind == QP_QUEUED && PtInRect(&xr, pt)) {
            if (row.index < g_queue.size()) g_queue.erase(g_queue.begin() + row.index);
            RefreshQueuePanel();
        } else if (row.kind == QP_QUEUED) {
            PlayQueued(row.index);
        } else if (row.index < g_auto.size()) {
            std::wstring path = g_auto[row.index];
            PlayAutoplay(&path);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        g_qpScroll -= MulDiv(GET_WHEEL_DELTA_WPARAM(wp), S(52) * 3, WHEEL_DELTA);
        QpBuild();   // clamps
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void SetFullView(bool on) {
    if (on == g_fullView || (on && g_cur < 0)) return;
    g_fullView = on;
    g_qpScroll = 0;
    g_qpHot = -1;
    if (on) EnsureAutoplay();
    else DropFullArt();
    SetFocus(on ? g_hwnd : g_list);   // the list is hidden in the full view
    Relayout();
    InvalidateRect(g_hwnd, nullptr, TRUE);
}

static void OpenDetail(int kind, int index);

// Index in g_albums of the playing song's album (rebuilt first), or -1 when its tags aren't read yet.
static int CurrentAlbum() {
    if (g_cur < 0 || !MetaOf((uint32_t)g_cur)) return -1;
    BuildAlbums();
    for (size_t i = 0; i < g_albums.size(); i++)
        if (std::find(g_albums[i].tracks.begin(), g_albums[i].tracks.end(), (uint32_t)g_cur) != g_albums[i].tracks.end())
            return (int)i;
    return -1;
}

// Clicking the now-playing cover, or the ⋯ menu's "Album": the playing song's album page; Back then returns to the Albums tab.
static void OpenCurrentAlbum() {
    int al = CurrentAlbum();
    if (al < 0) return;
    g_libTab = TAB_ALBUMS; g_gridView.clear();
    OpenDetail(OPEN_ALBUM, al);
}

// Opens the playing song's artist page (the artist its album is listed under, as on the Artists tab).
// Back then returns to the Artists tab. False when its tags aren't read yet.
static bool OpenCurrentArtist() {
    int al = CurrentAlbum();
    if (al >= 0) {
        const Album& a = g_albums[al];
        for (size_t i = 0; i < g_artists.size(); i++)
            if (_wcsicmp(g_artists[i].name.c_str(), a.artist.c_str()) == 0) {
                g_libTab = TAB_ARTISTS; g_gridView.clear();
                OpenDetail(OPEN_ARTIST, (int)i);
                return true;
            }
    }
    return false;
}

// ⋯ menu: "Artist" (the playing song's artist page), "Loop" (opens to Current track / Current playlist; picking the active one turns it off),
// "Sleep timer" (minutes or end of the current track, then pauses; same toggle rule, its header shows the
// time left) and "Autoplay". Each shows the accent dot while it's on.
// Track loop is the engine's own (it restarts the track, so ENDED never fires). While the sleep timer
// waits for the end of the track it is suspended, or that end would never come.
static void ApplyLoop() {
    if (g_engine) g_engine->SetLoop(g_loop == LOOP_TRACK && g_sleepMin != kSleepEndOfTrack);
}

static void ShowMoreMenu() {
    enum { MORE_AUTOPLAY = 10, MORE_ARTIST = 11, MORE_ALBUM = 12, MORE_SLEEP = 20, MORE_SLEEP_END = 99 };
    static const int kSleepChoices[] = { 5, 15, 30, 45, 60 };
    std::wstring sleepLabel = L"Sleep timer";
    if (g_sleepMin == kSleepEndOfTrack) sleepLabel += L" · end of track";
    else if (g_sleepMin) {
        ULONGLONG now = GetTickCount64();
        int left = g_sleepAt > now ? (int)((g_sleepAt - now + 59999) / 60000) : 0;
        sleepLabel += L" · " + Num(left) + L" min left";
    }
    std::vector<PopupItem> items = {
        { MORE_ARTIST, L"Artist", PI_ITEM, false, g_cur >= 0 && MetaOf((uint32_t)g_cur) != nullptr },
        { MORE_ALBUM, L"Album", PI_ITEM, false, g_cur >= 0 && MetaOf((uint32_t)g_cur) != nullptr },
        { 0, L"Loop", PI_DROPDOWN, g_loop != LOOP_OFF },
        { LOOP_TRACK, L"Current track", PI_ITEM, g_loop == LOOP_TRACK, true, true },
        { LOOP_LIST, L"Current playlist", PI_ITEM, g_loop == LOOP_LIST, true, true },
        { 0, sleepLabel, PI_DROPDOWN, g_sleepMin != 0 },
    };
    for (int m : kSleepChoices)
        items.push_back({ MORE_SLEEP + m, m < 60 ? Num(m) + L" minutes" : std::wstring(L"1 hour"),
                          PI_ITEM, g_sleepMin == m, true, true });
    items.push_back({ MORE_SLEEP_END, L"End of current track", PI_ITEM, g_sleepMin == kSleepEndOfTrack, true, true });
    items.push_back({ MORE_AUTOPLAY, L"Autoplay", PI_ITEM, g_autoplay });
    int pick = ShowPopup(g_more, std::move(items), true, POP_ABOVE);
    if (pick > MORE_SLEEP) {
        int m = pick == MORE_SLEEP_END ? kSleepEndOfTrack : pick - MORE_SLEEP;
        g_sleepMin = m == g_sleepMin ? 0 : m;
        KillTimer(g_hwnd, IDT_SLEEP);
        if (g_sleepMin > 0) {
            g_sleepAt = GetTickCount64() + (ULONGLONG)g_sleepMin * 60000;
            SetTimer(g_hwnd, IDT_SLEEP, (UINT)g_sleepMin * 60000, nullptr);
        }
        ApplyLoop();
    } else if (pick == MORE_ARTIST) {
        OpenCurrentArtist();
    } else if (pick == MORE_ALBUM) {
        OpenCurrentAlbum();
    } else if (pick == MORE_AUTOPLAY) {
        g_autoplay = !g_autoplay;
        g_autoActive = false;
        g_auto.clear();
        SaveSettings();
    } else if (pick) {
        g_loop = pick == g_loop ? LOOP_OFF : pick;
        ApplyLoop();
    }
}

static void ShowSortMenu() {   // sort keys, then the Ascending | Descending switch (applies at once)
    static const wchar_t* names[ORDER_COUNT] = { L"Default", L"Title", L"Artist", L"Album", L"Year",
                                                L"Length", L"Recently added" };
    std::vector<PopupItem> items;
    items.push_back({ 0, L"Sort by", PI_HEADER });
    bool grid = g_libraryMode;
    int cur = grid ? g_gridSort[g_libTab] : g_sortKey;
    for (int k = 0; k < ORDER_COUNT; k++) {
        if (grid) {   // grids: Default, Name, Year (albums), Recently added (albums / artists)
            bool ok = k == ORDER_DEFAULT || k == ORDER_TITLE || (k == ORDER_YEAR && g_libTab == TAB_ALBUMS)
                   || (k == ORDER_ADDED && g_libTab != TAB_PLAYLISTS);
            if (!ok) continue;
        }
        items.push_back({ IDM_SORT_BASE + k, grid && k == ORDER_TITLE ? L"Name" : names[k], PI_ITEM, k == cur });
    }
    items.push_back({ 0, L"", PI_SEPARATOR });
    PopupItem dir = { IDM_SORT_DIR, L"Ascending", PI_SWITCH, grid ? g_gridRev[g_libTab] : g_sortReverse };
    dir.sub = L"Descending";
    items.push_back(dir);
    if (int id = ShowPopup(g_sortBtn, std::move(items), true)) SendMessageW(g_hwnd, WM_COMMAND, id, 0);
}

static std::wstring KeyName(UINT vk) {
    if (!vk) return L"None";
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    bool ext = (vk >= VK_PRIOR && vk <= VK_DELETE) || vk == VK_DIVIDE || vk == VK_NUMLOCK;
    wchar_t buf[64];
    if (sc && GetKeyNameTextW((LONG)((sc << 16) | (ext ? 1u << 24 : 0)), buf, 64) > 0) return buf;
    return L"Key " + Num(vk);
}

// A popup that waits for one key: returns its virtual key, 0 for Backspace (no key), VK_ESCAPE to cancel
// (also when it is clicked away).
static UINT CaptureKey(const wchar_t* prompt) {
    g_popCapture = true;
    g_popKey = VK_ESCAPE;
    ShowPopup(g_settings, { { 0, prompt, PI_HEADER }, { 0, L"Esc cancels · Backspace clears", PI_HEADER } }, false);
    g_popCapture = false;
    return g_popKey == VK_BACK ? 0 : g_popKey;
}

// ---------------------------------------------------------------------------
// Update from GitHub releases: the only network access Bagel makes, and only when asked.
// ---------------------------------------------------------------------------
static bool g_updating, g_relaunch;

static std::wstring ExePath() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, n < MAX_PATH ? n : 0);
}

// GET https://github.com<path>. With location set, doesn't follow a redirect but returns its target;
// with file set, writes a 200 body there. Returns the HTTP status, 0 on any failure.
static DWORD GitHubGet(HINTERNET conn, const std::wstring& path, std::wstring* location, HANDLE file) {
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) return 0;
    DWORD status = 0, size = sizeof(status);
    if (location) { DWORD off = WINHTTP_DISABLE_REDIRECTS; WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof(off)); }
    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr) &&
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
        wchar_t buf[1024];
        DWORD len = sizeof(buf);
        if (location && WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, buf, &len, WINHTTP_NO_HEADER_INDEX)) *location = buf;
        static char chunk[16384];   // only the update thread uses it, one at a time (g_updating)
        DWORD got, wrote;
        while (file && status == 200) {
            if (!WinHttpReadData(req, chunk, sizeof(chunk), &got)) { status = 0; break; }   // cut off: don't keep half an exe
            if (!got) break;
            if (!WriteFile(file, chunk, got, &wrote, nullptr) || wrote != got) { status = 0; break; }
        }
    }
    WinHttpCloseHandle(req);
    return status;
}

// Worker: reads the latest tag from where /releases/latest redirects, and if it isn't ours,
// downloads that release's bagel.exe beside ours as bagel.exe.new (WM_APP_UPDATE swaps it in).
static DWORD WINAPI UpdateThread(void* hwnd) {
    std::wstring* tag = new std::wstring;
    HINTERNET s = WinHttpOpen(L"Bagel", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET c = s ? WinHttpConnect(s, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    std::wstring loc;
    if (c && GitHubGet(c, L"/skroiv/bagel/releases/latest", &loc, nullptr) / 100 == 3) {
        size_t at = loc.find(L"/releases/tag/");
        if (at != std::wstring::npos) *tag = loc.substr(at + 14);
    }
    if (!tag->empty() && *tag != kVersionTag) {
        std::wstring part = ExePath() + L".new";
        HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        bool ok = f != INVALID_HANDLE_VALUE && GitHubGet(c, L"/skroiv/bagel/releases/download/" + *tag + L"/bagel.exe", nullptr, f) == 200;
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        if (!ok) { DeleteFileW(part.c_str()); tag->clear(); }
    }
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    if (!PostMessageW((HWND)hwnd, WM_APP_UPDATE, 0, (LPARAM)tag)) delete tag;
    return 0;
}

static void CheckForUpdates() {
    if (g_updating) return;
    HANDLE th = CreateThread(nullptr, 0, UpdateThread, g_hwnd, 0, nullptr);
    if (th) { g_updating = true; CloseHandle(th); }
}

static void OnUpdateChecked(std::wstring tag) {
    g_updating = false;
    std::wstring exe = ExePath(), fresh = exe + L".new", old = exe + L".old";
    if (tag.empty()) {
        MessageBoxW(g_hwnd, L"Couldn't check for updates. Check your internet connection and try again.", kAppName, MB_ICONWARNING);
    } else if (tag == kVersionTag) {
        MessageBoxW(g_hwnd, (std::wstring(L"Bagel is up to date (") + kVersionTag + L").").c_str(), kAppName, MB_ICONINFORMATION);
    } else if (MessageBoxW(g_hwnd, (L"Bagel " + tag + L" is ready (you have " + kVersionTag + L").\nRestart Bagel now to update?").c_str(),
                           kAppName, MB_YESNO | MB_ICONQUESTION) != IDYES) {
        DeleteFileW(fresh.c_str());
    } else if (DeleteFileW(old.c_str()), !MoveFileExW(exe.c_str(), old.c_str(), 0)) {   // a running exe can be renamed, not overwritten
        DeleteFileW(fresh.c_str());
        MessageBoxW(g_hwnd, L"Couldn't update: Bagel's folder isn't writable.", kAppName, MB_ICONWARNING);
    } else if (!MoveFileExW(fresh.c_str(), exe.c_str(), 0)) {
        MoveFileExW(old.c_str(), exe.c_str(), 0);
        DeleteFileW(fresh.c_str());
        MessageBoxW(g_hwnd, L"Couldn't update: the new version couldn't be put in place.", kAppName, MB_ICONWARNING);
    } else {
        g_relaunch = true;   // started after the message loop, once this window has let go of its hotkeys
        DestroyWindow(g_hwnd);
    }
}

static void ShowSettingsMenu() {
    std::vector<PopupItem> items;
    items.push_back({ IDC_ADD, L"Add folders…" });
    items.push_back({ IDM_RESCAN, L"Rescan library", PI_ITEM, false, !g_folders.empty() });
    if (!g_folders.empty()) {   // the old submenu, inline: one line per folder
        items.push_back({ 0, L"Remove folder", PI_HEADER });
        for (size_t i = 0; i < g_folders.size(); i++)
            items.push_back({ IDM_REMOVE_BASE + (int)i, g_folders[i] });
    }
    items.push_back({ 0, L"Keybinds", PI_DROPDOWN });
    items.push_back({ IDM_KEY_LOCAL, L"Play / pause:  " + KeyName(g_keyLocal), PI_ITEM, false, true, true });
    items.push_back({ IDM_KEY_GLOBAL, L"Play / pause anywhere:  " + KeyName(g_keyGlobal), PI_ITEM, false, true, true });
    items.push_back({ IDM_UPDATE, g_updating ? L"Checking for updates…" : L"Check for updates", PI_ITEM, false, !g_updating });
    items.push_back({ 0, L"by skroiv", PI_HEADER });   // never highlighted, no separator above it
    int id = ShowPopup(g_settings, std::move(items), false);
    if (id == IDM_KEY_LOCAL || id == IDM_KEY_GLOBAL) {
        bool global = id == IDM_KEY_GLOBAL;
        UINT vk = CaptureKey(global ? L"Press a key to play / pause from anywhere" : L"Press a key to play / pause");
        if (vk == VK_ESCAPE) return;
        if (global) {
            UINT old = g_keyGlobal;
            if (!SetGlobalKey(vk)) {
                MessageBoxW(g_hwnd, (KeyName(vk) + L" is already used by another app.").c_str(), L"Bagel", MB_ICONWARNING);
                SetGlobalKey(old);
                return;
            }
        } else g_keyLocal = vk;
        SaveSettings();
    } else if (id) SendMessageW(g_hwnd, WM_COMMAND, id, 0);
}

// ---------------------------------------------------------------------------
// Layout / fonts
// ---------------------------------------------------------------------------
static void CreateFonts() {
    if (g_font) DeleteObject(g_font);
    if (g_fontBold) DeleteObject(g_fontBold);
    if (g_fontIcon) DeleteObject(g_fontIcon);
    if (g_fontIconBig) DeleteObject(g_fontIconBig);
    if (g_fontIconLarge) DeleteObject(g_fontIconLarge);
    if (g_fontTitle) DeleteObject(g_fontTitle);
    NONCLIENTMETRICSW ncm = { sizeof(ncm) };
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, g_dpi);
    // Calibri (ships with Windows, so nothing is embedded): the system's text size scaled up by 7/6,
    // since Calibri runs small. It has no semibold, so emphasis is its bold.
    LOGFONTW lf = ncm.lfMessageFont;
    lstrcpyW(lf.lfFaceName, L"Calibri");
    lf.lfHeight = MulDiv(lf.lfHeight, 7, 6);
    lf.lfWeight = FW_NORMAL;
    g_font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_BOLD;
    g_fontBold = CreateFontIndirectW(&lf);
    lf.lfHeight = -S(19);   // album / artist heading
    g_fontTitle = CreateFontIndirectW(&lf);
    lf = ncm.lfMessageFont;
    lf.lfHeight = -S(16);
    lstrcpyW(lf.lfFaceName, L"Segoe MDL2 Assets");   // Windows' icon font (10 and 11)
    g_fontIcon = CreateFontIndirectW(&lf);
    lf.lfHeight = -S(20);   // Home glyph: sized to match the drawn 2x2 Library icon next to it
    g_fontIconLarge = CreateFontIndirectW(&lf);
    lf.lfHeight = -S(44);   // placeholder note on album covers without art
    g_fontIconBig = CreateFontIndirectW(&lf);
}

// Sends volume/mute to the engine and picks the speaker glyph (Segoe MDL2: Mute, Volume1..3).
// The slider is linear but loudness isn't: a cubic curve keeps the low end quiet (1% is 0.0001 amplitude).
static void ApplyVolume() {
    double v = g_volume / 100.0;
    if (g_engine) g_engine->SetVolume(g_muted ? 0.0 : v * v * v);
    const wchar_t* glyph = (g_muted || g_volume == 0) ? L""
                         : g_volume < 34 ? L"" : g_volume < 67 ? L"" : L"";
    SetWindowTextW(g_volIcon, glyph);   // kept for screen readers; drawn by DrawShapeIcon (WM_DRAWITEM)
    InvalidateRect(g_volIcon, nullptr, FALSE);
    // the slider's fill shows mute too; the trackbar caches its drawing and ignores a plain
    // InvalidateRect, but re-setting its range with redraw makes it custom-draw again
    SendMessageW(g_vol, TBM_SETRANGEMAX, TRUE, 100);
}

// While the volume changes, the time readout (just above the slider) shows it for a moment.
static void ShowVolume() {
    wchar_t buf[32];
    if (g_muted) lstrcpyW(buf, L"Muted");
    else swprintf(buf, 32, L"Volume %d%%", g_volume);
    g_volShowing = false;
    SetWindowTextW(g_time, buf);
    g_volShowing = true;
    SetTimer(g_hwnd, IDT_VOLPCT, 1500, nullptr);   // restarted by every change
    if (!g_loaded && g_cur < 0) Relayout();   // no player bar: shown left of the track count
}

// Up / Down: volume ±5%, from the level rounded to the nearest 5 (47 goes to 50 up, 40 down). Unmutes,
// as moving the slider does.
static void StepVolume(int by) {
    g_volume = std::clamp((g_volume + 2) / 5 * 5 + by, 0, 100);
    g_muted = false;
    SendMessageW(g_vol, TBM_SETPOS, TRUE, g_volume);
    ApplyVolume();
    ShowVolume();
}

static void ApplyFonts() {
    HWND normal[] = { g_search, g_list, g_time, g_status, g_tabSongs, g_tabAlbums, g_tabArtists, g_tabPlaylists };
    for (HWND h : normal) SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    HWND icons[] = { g_settings, g_sortBtn, g_back, g_prev, g_play, g_next, g_volIcon, g_more, g_playAll, g_shuffleBtn };
    for (HWND h : icons) SendMessageW(h, WM_SETFONT, (WPARAM)g_fontIcon, TRUE);
    SendMessageW(g_queueBtn, WM_SETFONT, (WPARAM)g_fontIconLarge, TRUE);
    SendMessageW(g_nowPlaying, WM_SETFONT, (WPARAM)g_fontBold, TRUE);
    SendMessageW(g_detailTitle, WM_SETFONT, (WPARAM)g_fontTitle, TRUE);
    SendMessageW(g_renameEdit, WM_SETFONT, (WPARAM)g_fontTitle, TRUE);
}

// Song rows: height comes from the small image list; the slot it reserves holds the cover.
// Album grid (icon view): the normal image list sizes each icon slot, the spacing sizes each cell.
static void ApplyRowHeight() {
    HIMAGELIST il = ImageList_Create(S(40), S(40), ILC_COLOR32, 0, 1);
    HIMAGELIST old = ListView_SetImageList(g_list, il, LVSIL_SMALL);
    if (old) ImageList_Destroy(old);
    int slot = CoverSize() + S(16);
    il = ImageList_Create(slot, slot, ILC_COLOR32, 0, 1);
    old = ListView_SetImageList(g_list, il, LVSIL_NORMAL);
    if (old) ImageList_Destroy(old);   // the cell spacing is set in Layout (it depends on the width)
}

static void Relayout();

// Library grid <-> song list. The same list control switches between icon and details view.
static void SetLibraryMode(bool on) {
    g_libraryMode = on;
    g_hotRow = -1;
    g_openKind = OPEN_NONE;
    g_openKey.clear();
    g_openIndex = -1;
    g_shuffled = false;
    if (on) BuildAlbums();
    SetWindowTextW(g_search, L"");   // the search means something different in each view
    KillTimer(g_hwnd, IDT_SEARCH);
    ListView_SetView(g_list, on ? LV_VIEW_ICON : LV_VIEW_DETAILS);
    RebuildView();
    ListView_EnsureVisible(g_list, 0, FALSE);
    for (HWND b : { g_tabSongs, g_tabAlbums, g_tabArtists, g_tabPlaylists }) InvalidateRect(b, nullptr, FALSE);
    Relayout();   // tab bar, or back button + heading
}

// Songs / Playlists / Albums / Artists. Also leaves an open album/artist/playlist (Back, Esc).
static void SetLibTab(int tab) {
    bool grid = tab != TAB_SONGS;
    if (tab == g_libTab && grid == g_libraryMode && g_openKind == OPEN_NONE) return;
    g_libTab = tab;
    g_gridView.clear();   // it holds the old tab's indices; the list may ask for items (e.g. while switching view) before RebuildView
    if (grid != g_libraryMode || g_openKind != OPEN_NONE) { SetLibraryMode(grid); return; }
    g_hotRow = -1;
    SetWindowTextW(g_search, L"");
    KillTimer(g_hwnd, IDT_SEARCH);
    RebuildView();
    ListView_EnsureVisible(g_list, 0, FALSE);
    for (HWND b : { g_tabSongs, g_tabAlbums, g_tabArtists, g_tabPlaylists }) InvalidateRect(b, nullptr, FALSE);
}

// Shows one album / artist / playlist's tracks, with the back button and its name as the heading.
static void OpenDetail(int kind, int index) {
    SetFullView(false);   // Artist / Album from the ⋯ menu
    SetLibraryMode(false);
    g_openKind = kind;
    g_openIndex = index;
    const std::wstring& name = kind == OPEN_ALBUM ? g_albums[index].name
                             : kind == OPEN_ARTIST ? g_artists[index].name : g_playlists[index].name;
    g_openKey = kind == OPEN_ALBUM ? g_albums[index].key : name;
    SetWindowTextW(g_detailTitle, name.c_str());
    RebuildView();
    InvalidateRect(g_shuffleBtn, nullptr, FALSE);
    Relayout();   // swap the tab bar for the back button
}

// Plays the open album/artist/playlist from the top, in its own order or shuffled (a new shuffle each time).
static void PlayOpenList(bool shuffle) {
    if (g_openKind == OPEN_NONE) return;
    g_shuffled = shuffle;
    if (shuffle) g_shuffleSeed = AutoRand() | 1;
    RebuildView();
    ListView_EnsureVisible(g_list, 0, FALSE);
    InvalidateRect(g_shuffleBtn, nullptr, FALSE);
    PlayRow(0);
}

// ---- playlists ----
static void StartRename() {   // edit box over the heading; Enter or clicking away saves, Esc cancels
    if (g_openKind != OPEN_PLAYLIST) return;
    g_renaming = true;
    SetWindowTextW(g_renameEdit, g_playlists[g_openIndex].name.c_str());
    ShowWindow(g_detailTitle, SW_HIDE);
    ShowWindow(g_renameEdit, SW_SHOW);
    SetFocus(g_renameEdit);
    SendMessageW(g_renameEdit, EM_SETSEL, 0, -1);
    Relayout();   // the buttons move past the edit box
}

static void EndRename(bool save) {
    if (!g_renaming) return;
    g_renaming = false;   // first: hiding the edit moves focus, which would end the rename again
    bool hadFocus = GetFocus() == g_renameEdit;   // Enter/Esc; a click elsewhere already moved focus
    wchar_t name[128];
    GetWindowTextW(g_renameEdit, name, 128);
    if (save && name[0] && g_openKind == OPEN_PLAYLIST) {
        g_playlists[g_openIndex].name = name;
        g_openKey = name;
        SetWindowTextW(g_detailTitle, name);
        SavePlaylists();
    }
    ShowWindow(g_renameEdit, SW_HIDE);
    ShowWindow(g_detailTitle, g_openKind != OPEN_NONE ? SW_SHOW : SW_HIDE);
    Relayout();   // the buttons follow the (new) heading again
    if (hadFocus) SetFocus(g_list);
}

// New playlist (optionally starting with one song), opened with its name ready to type.
static void NewPlaylist(int32_t firstTrack) {
    std::wstring name = L"New playlist";
    for (int n = 2;; n++) {   // keep names distinct so the grid stays readable
        bool taken = false;
        for (auto& p : g_playlists) taken |= _wcsicmp(p.name.c_str(), name.c_str()) == 0;
        if (!taken) break;
        name = L"New playlist " + Num(n);
    }
    g_playlists.push_back({ name, {} });
    if (firstTrack >= 0) g_playlists.back().paths.push_back(g_lib->Path(firstTrack));
    SavePlaylists();
    g_libTab = TAB_PLAYLISTS; g_gridView.clear();  // so Back lands on the Playlists tab
    OpenDetail(OPEN_PLAYLIST, (int)g_playlists.size() - 1);
    StartRename();
}

// Opens a grid item (index into g_gridView). Clicking the "+" tile creates a playlist; Enter (`byKey`) never does.
static void OpenGridItem(int viewIndex, bool byKey = false) {
    if (viewIndex < 0 || viewIndex >= (int)g_gridView.size()) return;
    uint32_t v = g_gridView[viewIndex];
    if (g_libTab == TAB_PLAYLISTS && v == kNewTile) { if (!byKey) NewPlaylist(-1); }
    else OpenDetail(g_libTab == TAB_ALBUMS ? OPEN_ALBUM : g_libTab == TAB_ARTISTS ? OPEN_ARTIST : OPEN_PLAYLIST, (int)v);
}

static int32_t g_ctxTrack = -1, g_ctxEntry = -1;   // what the song menu acts on (read back in WM_COMMAND)

// Right-click on a song row: queue it, add it to a playlist (or a new one); inside a playlist, also remove it.
static void ShowSongMenu(int row) {
    if (row < 0 || row >= (int)g_view.size()) return;
    g_ctxTrack = (int32_t)g_view[row];
    g_ctxEntry = g_openKind == OPEN_PLAYLIST ? g_viewEntry[row] : -1;
    std::vector<PopupItem> items;
    items.push_back({ IDM_QUEUE_ADD, L"Add to queue" });
    if (g_ctxEntry >= 0) items.push_back({ IDM_PL_REMOVE, L"Remove from playlist" });
    items.push_back({ 0, L"Add to playlist", PI_HEADER });
    for (size_t p = 0; p < g_playlists.size(); p++) items.push_back({ IDM_ADDTO_BASE + (int)p, g_playlists[p].name });
    items.push_back({ IDM_ADDTO_NEW, L"New playlist…" });
    if (int id = ShowPopup(g_list, std::move(items), false, POP_AT_CURSOR)) SendMessageW(g_hwnd, WM_COMMAND, id, 0);
}

// Right-click on a grid tile: play or shuffle it (opens it); playlists can also be renamed or
// deleted (delete asks once more).
static void ShowTileMenu(int viewIndex) {
    if (viewIndex < 0 || viewIndex >= (int)g_gridView.size() || g_gridView[viewIndex] == kNewTile) return;
    int32_t pl = (int32_t)g_gridView[viewIndex];
    int kind = g_libTab == TAB_ALBUMS ? OPEN_ALBUM : g_libTab == TAB_ARTISTS ? OPEN_ARTIST : OPEN_PLAYLIST;
    std::vector<PopupItem> items = { { IDC_PLAY_ALL, L"Play" }, { IDC_SHUFFLE, L"Shuffle play" } };
    if (kind == OPEN_PLAYLIST) {
        items.push_back({ IDM_PL_RENAME, L"Rename" });
        items.push_back({ IDM_PL_DELETE, L"Delete" });
    }
    // tags arriving while the menu is open rebuild g_albums/g_artists (WM_APP_META), moving the indices:
    // remember what was clicked and find it again afterwards
    std::wstring key = kind == OPEN_ALBUM ? g_albums[pl].key : kind == OPEN_ARTIST ? g_artists[pl].name : L"";
    int id = ShowPopup(g_list, std::move(items), false, POP_AT_CURSOR);
    if (kind != OPEN_PLAYLIST && id) {
        pl = FindOpenIndex(kind, key);
        if (pl < 0) return;
    }
    if (id == IDC_PLAY_ALL || id == IDC_SHUFFLE) {
        OpenDetail(kind, pl);
        PlayOpenList(id == IDC_SHUFFLE);
    } else if (id == IDM_PL_RENAME) {
        OpenDetail(OPEN_PLAYLIST, pl);
        StartRename();
    } else if (id == IDM_PL_DELETE) {
        std::vector<PopupItem> confirm = { { 0, L"Delete “" + g_playlists[pl].name + L"”?", PI_HEADER },
                                           { IDM_PL_DELETE, L"Delete" }, { 0, L"Cancel" } };
        if (ShowPopup(g_list, std::move(confirm), false, POP_AT_CURSOR) != IDM_PL_DELETE) return;
        g_playlists.erase(g_playlists.begin() + pl);
        SavePlaylists();
        RebuildView();
    }
}

static void Layout(int w, int h) {
    int m = S(10), rowH = S(32), btnH = S(36);

    // top row: [search box][Songs][Playlists][Albums][Artists][track count][cog]
    // The tabs sit at a fixed place: the count gets a fixed reserve (S(240), right-aligned, ellipsized past
    // it), so a count of another width on another tab doesn't shift them.
    HDWP d = BeginDeferWindowPos(32);
    bool full = g_fullView;   // full view: the library controls are hidden (lib), the queue panel shown
    UINT lib = SWP_NOZORDER | (full ? SWP_HIDEWINDOW : SWP_SHOWWINDOW);
    // The player bar (now-playing line + controls) only shows once a song is loaded; before that the list
    // runs to the bottom, and the volume readout (g_time) appears left of the track count instead.
    bool player = g_loaded || g_cur >= 0;
    bool volTop = !player && g_volShowing;
    int cogX = w - m - rowH;
    d = DeferWindowPos(d, g_settings, nullptr, cogX, m, rowH, rowH, lib);
    HWND tabs[] = { g_tabSongs, g_tabPlaylists, g_tabAlbums, g_tabArtists };
    int tabW[4], tabGap = S(2), tabsW = 3 * tabGap;
    HDC tdc = GetDC(g_hwnd);
    HGDIOBJ tof = SelectObject(tdc, g_font);
    for (int k = 0; k < 4; k++) {   // tabs fit their labels
        wchar_t label[32];
        int len = GetWindowTextW(tabs[k], label, 32);
        SIZE sz = {};
        GetTextExtentPoint32W(tdc, label, len, &sz);
        tabW[k] = sz.cx + S(20);
        tabsW += tabW[k];
    }
    SelectObject(tdc, tof);
    ReleaseDC(g_hwnd, tdc);
    int tabsX = std::max(m + S(128), cogX - S(12) - S(240) - S(8) - tabsW), tx = tabsX;
    for (int k = 0; k < 4; k++) {
        d = DeferWindowPos(d, tabs[k], nullptr, tx, m + S(3), tabW[k], rowH - S(6), lib);
        tx += tabW[k] + tabGap;
    }
    int statusX = tx - tabGap + S(8), statusR = cogX - S(12);
    RECT volTopR = {};
    if (volTop) {   // the count is right-aligned: the readout goes just left of its text
        wchar_t count[260];
        int len = GetWindowTextW(g_status, count, 260);
        HDC sdc = GetDC(g_hwnd);
        HGDIOBJ sof = SelectObject(sdc, g_font);
        SIZE sz = {};
        GetTextExtentPoint32W(sdc, count, len, &sz);
        SelectObject(sdc, sof);
        ReleaseDC(g_hwnd, sdc);
        int volW = S(100), right = std::max(statusX + volW, (int)(statusR - sz.cx - S(12)));
        volTopR = { right - volW, m + (rowH - S(20)) / 2, right, m + (rowH - S(20)) / 2 + S(20) };
        statusX = right;
    }
    d = DeferWindowPos(d, g_status, nullptr, statusX, m, std::max(0, statusR - statusX), rowH, lib);
    g_searchBox = full ? RECT{} : RECT{ m, m, tabsX - S(8), m + rowH };
    // inside the box: magnifier (painted) | edit | sort button (every tab; not in a playlist)
    int editH = S(20), iconArea = S(34), sortSz = S(28);
    bool sortShown = g_openKind != OPEN_PLAYLIST && !full;   // an open playlist keeps its own order
    int sortX = tabsX - S(8) - S(4) - sortSz;
    d = DeferWindowPos(d, g_sortBtn, nullptr, sortX, m + (rowH - sortSz) / 2, sortSz, sortSz,
                       SWP_NOZORDER | (sortShown ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    int editRight = sortShown || full ? sortX - S(4) : tabsX - S(8) - S(12);
    d = DeferWindowPos(d, g_search, nullptr, m + iconArea, m + (rowH - editH) / 2,
                       std::max(S(20), editRight - m - iconArea), editH, lib);

    // second row, only inside an album/artist/playlist: [<-] title [play][shuffle]
    // The heading is sized to its text so the buttons follow right after it; a long one ellipsizes,
    // leaving the buttons room at the right (S(12): clear of the scroll gutter).
    // In the full view only the back button shows, at the top left.
    bool detail = g_openKind != OPEN_NONE, detailRow = detail && !full;
    int barY = m + rowH + S(8), barH = S(32);
    auto show = [](bool on) { return (UINT)(SWP_NOZORDER | (on ? SWP_SHOWWINDOW : SWP_HIDEWINDOW)); };
    d = DeferWindowPos(d, g_back, nullptr, m, full ? m : barY, barH, barH, show(detailRow || full));
    int titleX = m + barH + S(10), btnsW = 2 * barH + S(4);
    int titleMax = std::max(0, w - m - S(12) - btnsW - S(12) - titleX);
    int renameW = std::min(titleMax, S(360));
    int textW = 0;
    if (detail) {
        wchar_t heading[260];
        int len = GetWindowTextW(g_detailTitle, heading, 260);
        HDC hdc = GetDC(g_hwnd);
        HGDIOBJ hof = SelectObject(hdc, g_fontTitle);
        SIZE sz = {};
        GetTextExtentPoint32W(hdc, heading, len, &sz);
        SelectObject(hdc, hof);
        ReleaseDC(g_hwnd, hdc);
        textW = sz.cx + S(4);
    }
    int titleW = std::min(titleMax, g_renaming ? renameW : textW);
    int playX = titleX + titleW + S(12), shufX = playX + barH + S(4);
    d = DeferWindowPos(d, g_playAll, nullptr, playX, barY, barH, barH, show(detailRow));
    d = DeferWindowPos(d, g_shuffleBtn, nullptr, shufX, barY, barH, barH, show(detailRow));
    d = DeferWindowPos(d, g_detailTitle, nullptr, titleX, barY, std::min(titleMax, textW), barH, show(detailRow && !g_renaming));
    // rename box sits over the heading; StartRename/EndRename handle showing it
    d = DeferWindowPos(d, g_renameEdit, nullptr, titleX, barY + (barH - S(26)) / 2, renameW, S(26), SWP_NOZORDER);

    UINT bar = SWP_NOZORDER | (player ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
    int ctrlY = h - m - btnH;
    int npY = ctrlY - S(8) - S(20);
    // The list is made wider by the native scroll bar's width and clipped back with a window
    // region, so the native bar is never seen; the slim bar sits in the gutter beside it.
    int listY = detail ? barY + barH + S(8) : m + rowH + m;
    int listH = std::max(0, (player ? npY - S(8) : h - m) - listY);
    int gutter = S(12), sbw = GetSystemMetricsForDpi(SM_CXVSCROLL, g_dpi);
    int visW = std::max(S(100), w - 2 * m - gutter);
    d = DeferWindowPos(d, g_list, nullptr, m, listY, visW + sbw, listH, lib);
    d = DeferWindowPos(d, g_scroll, nullptr, m + visW, listY, gutter, listH, lib);

    // Full view: the queue panel takes the right side, top to bottom; the controls row runs along the
    // bottom of what's left (barR), and the cover with title and artist fills the space above it.
    // The controls need about S(470); in a window too narrow for that plus a S(220) panel, the panel
    // goes (the queue button still opens the queue).
    int panelW = std::min(S(400), w * 36 / 100);
    panelW = std::min(panelW, w - 2 * m - S(16) - S(470));
    bool panel = full && panelW >= S(220);
    int panelX = w - m - panelW;
    d = DeferWindowPos(d, g_queuePanel, nullptr, panelX, m, std::max(0, panelW), std::max(0, h - 2 * m), show(panel));
    int barR = panel ? panelX - S(16) : w - m;
    int timeW = S(120), coverSz = ctrlY + btnH - npY, leftX = full ? m : m + coverSz + S(12);   // cover: now-playing line + controls
    d = DeferWindowPos(d, g_npCover, nullptr, m, npY, coverSz, coverSz, show(player && !full));
    d = DeferWindowPos(d, g_nowPlaying, nullptr, leftX + S(4), npY, barR - timeW - S(4) - leftX - S(4), S(20), show(player && !full));
    if (player) d = DeferWindowPos(d, g_time, nullptr, barR - timeW, npY, timeW, S(20), bar);
    else d = DeferWindowPos(d, g_time, nullptr, volTopR.left, volTopR.top, volTopR.right - volTopR.left, S(20), show(volTop && !full));
    if (full) {
        int top = m + barH + S(12), bottom = npY - S(16), titleH = S(36), subH = S(24);
        int leftW = barR - m, textH = titleH + subH + S(10);
        int sz = std::max(0, std::min(leftW, bottom - top - textH));
        int y = top + std::max(0, (bottom - top - sz - textH) / 2), x = m + (leftW - sz) / 2;
        g_fullCover = { x, y, x + sz, y + sz };
        g_fullTitle = { m, y + sz + S(10), barR, y + sz + S(10) + titleH };
        g_fullSub = { m, g_fullTitle.bottom, barR, g_fullTitle.bottom + subH };
        g_fullArea = { m, y, barR, g_fullSub.bottom };
    } else {
        g_fullCover = g_fullTitle = g_fullSub = g_fullArea = RECT{};
    }

    int x = leftX;
    HWND tb[] = { g_prev, g_play, g_next };
    int tpH = S(32);   // transport buttons: a bit smaller than the row, centred on it
    for (HWND b : tb) { d = DeferWindowPos(d, b, nullptr, x, ctrlY + (btnH - tpH) / 2, tpH, tpH, bar); x += tpH + S(4); }
    x += S(10);
    // right end: [speaker][volume][queue][...]
    int volW = S(110), iconW = S(28), moreW = S(30), volX = barR - 2 * moreW - S(6) - volW;
    d = DeferWindowPos(d, g_queueBtn, nullptr, barR - 2 * moreW - S(2), ctrlY + (btnH - moreW) / 2 + S(1), moreW, moreW, bar);   // +S(1): its glyph sits 1 px high
    d = DeferWindowPos(d, g_seek, nullptr, x, ctrlY + S(4), std::max(S(40), volX - iconW - S(12) - x), btnH - S(8), bar);
    d = DeferWindowPos(d, g_volIcon, nullptr, volX - iconW, ctrlY, iconW, btnH, bar);
    d = DeferWindowPos(d, g_vol, nullptr, volX, ctrlY + S(4), volW, btnH - S(8), bar);
    d = DeferWindowPos(d, g_more, nullptr, barR - moreW, ctrlY + (btnH - moreW) / 2, moreW, moreW, bar);
    EndDeferWindowPos(d);
    SetWindowRgn(g_list, CreateRectRgn(0, 0, visW, listH), TRUE);   // the system owns the region afterwards

    // Columns add up to the visible width, so the list never shows its (unthemed, light) horizontal
    // scroll bar; narrow windows drop Year, then Album, then Artist. Title takes the rest.
    int colW[5] = { 0, S(180), S(200), S(64), S(72) };
    int others = colW[1] + colW[2] + colW[3] + colW[4];
    for (int c : { 3, 2, 1 })
        if (visW - others < S(220)) { others -= colW[c]; colW[c] = 0; }
    colW[0] = std::max(0, visW - others);
    for (int c = 0; c < 5; c++)
        if (ListView_GetColumnWidth(g_list, c) != colW[c]) ListView_SetColumnWidth(g_list, c, colW[c]);

    // Album grid: as many columns as fit the visible width, spread evenly across it (the list's own
    // layout would use the clipped-away scroll-bar strip too, cutting off or crowding the last column).
    int slot = CoverSize() + S(16), cols = std::max(1, visW / (slot + S(12)));
    DWORD spacing = ListView_GetItemSpacing(g_list, FALSE);
    int pitch = std::max(slot + S(12), visW / cols), rowPitch = slot + S(56);
    if (LOWORD(spacing) != pitch || HIWORD(spacing) != rowPitch) {
        ListView_SetIconSpacing(g_list, pitch, rowPitch);
        if (g_libraryMode) ListView_Arrange(g_list, LVA_DEFAULT);
    }
}

static void Relayout() {
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    Layout(rc.right, rc.bottom);
}

// Clicking a trackbar's channel jumps straight to that spot (instead of paging).
static LRESULT CALLBACK TrackbarProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    // the trackbar only repaints around the moving thumb, which would leave stale channel fill behind
    if (msg == WM_PAINT && !wp) InvalidateRect(h, nullptr, FALSE);
    // keep the focus rectangle hidden even after keyboard use (Windows would otherwise turn it back on)
    if ((msg == WM_UPDATEUISTATE || msg == WM_CHANGEUISTATE) && LOWORD(wp) == UIS_CLEAR)
        wp = MAKEWPARAM(UIS_CLEAR, HIWORD(wp) & ~UISF_HIDEFOCUS);
    if (msg == WM_LBUTTONDOWN) {
        RECT thumb, ch;
        SendMessageW(h, TBM_GETTHUMBRECT, 0, (LPARAM)&thumb);
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (!PtInRect(&thumb, pt)) {
            SendMessageW(h, TBM_GETCHANNELRECT, 0, (LPARAM)&ch);
            int mn = (int)SendMessageW(h, TBM_GETRANGEMIN, 0, 0), mx = (int)SendMessageW(h, TBM_GETRANGEMAX, 0, 0);
            int half = (thumb.right - thumb.left) / 2;
            int span = std::max(1, (int)(ch.right - ch.left) - 2 * half);
            int pos = std::clamp(mn + MulDiv(pt.x - ch.left - half, mx - mn, span), mn, mx);
            SendMessageW(h, TBM_SETPOS, TRUE, pos);
            SendMessageW(GetParent(h), WM_HSCROLL, MAKEWPARAM(TB_THUMBTRACK, pos), (LPARAM)h);
            // default handling now grabs the thumb (it's under the cursor) so dragging continues
        }
    }
    return DefSubclassProc(h, msg, wp, lp);
}

// Every scroll (wheel, keys, smooth-scroll animation, item count change) repaints the list,
// so its WM_PAINT is where the slim scroll bar learns it must follow.
static LRESULT CALLBACK ListProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE) {   // hover highlight
        int row = -1;
        if (msg == WM_MOUSEMOVE) {
            if (g_libraryMode) {
                row = GridAt(pt);
            } else {
                LVHITTESTINFO hi = {};
                hi.pt = pt;
                row = ListView_HitTest(h, &hi);
            }
            // re-armed on every move: a click runs the list's drag-detect loop, which ends our leave tracking,
            // and the clicked row then stayed highlighted after the pointer left the list
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
            TrackMouseEvent(&t);
        }
        if (row != g_hotRow) {
            int old = g_hotRow;
            g_hotRow = row;
            if (g_libraryMode) {
                InvalidateRect(h, nullptr, FALSE);   // our album cells overflow the list's own item rects
            } else {
                if (old >= 0) ListView_RedrawItems(h, old, old);
                if (row >= 0) ListView_RedrawItems(h, row, row);
            }
        }
    }
    // Album grid: one click on a cell opens the album (the list's own hit areas are smaller than our cells).
    if (g_libraryMode && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)) {
        SetFocus(h);
        OpenGridItem(GridAt(pt));
        return 0;
    }
    if (g_libraryMode && msg == WM_RBUTTONDOWN) {   // tiles: play / shuffle (playlists: rename / delete too)
        ShowTileMenu(GridAt(pt));
        return 0;
    }
    LRESULT r = DefSubclassProc(h, msg, wp, lp);
    if (msg == WM_PAINT) {
        static SCROLLINFO last;
        SCROLLINFO si = { sizeof(si), SIF_ALL };
        GetScrollInfo(h, SB_VERT, &si);
        if (si.nPos != last.nPos || si.nPage != last.nPage || si.nMax != last.nMax) {
            last = si;
            InvalidateRect(g_scroll, nullptr, FALSE);
        }
    }
    return r;
}

// ---- slim scroll bar ----
struct ScrollGeo { bool show; int y, h, track, pad, range, pos; };

static ScrollGeo GetScrollGeo() {
    ScrollGeo g = {};
    SCROLLINFO si = { sizeof(si), SIF_ALL };
    if (!GetScrollInfo(g_list, SB_VERT, &si)) return g;
    int total = si.nMax - si.nMin + 1, page = (int)si.nPage;
    if (page <= 0 || total <= page) return g;   // everything fits: no bar
    RECT rc;
    GetClientRect(g_scroll, &rc);
    g.pad = S(4);
    g.track = rc.bottom - 2 * g.pad;
    g.h = std::max(S(32), MulDiv(g.track, page, total));
    g.range = total - page;
    g.pos = si.nPos;
    g.y = g.pad + MulDiv(g.track - g.h, g.pos, g.range);
    g.show = true;
    return g;
}

static void ScrollListTo(int pos) {   // scroll units: rows in the song list, pixels in the album grid
    ScrollGeo g = GetScrollGeo();
    if (!g.show || ListView_GetItemCount(g_list) == 0) return;
    pos = std::clamp(pos, 0, g.range);
    if (g_libraryMode) {
        ListView_Scroll(g_list, 0, pos - g.pos);
    } else {
        RECT r;
        ListView_GetItemRect(g_list, 0, &r, LVIR_BOUNDS);
        ListView_Scroll(g_list, 0, (pos - g.pos) * (r.bottom - r.top));
    }
}

static LRESULT CALLBACK ScrollProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    static bool hot = false, dragging = false;
    static int grab = 0;   // where on the thumb the mouse grabbed it
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        FillSolid(dc, rc, kBg);
        ScrollGeo g = GetScrollGeo();
        if (g.show) {
            int w = (hot || dragging) ? S(8) : S(5);
            int x = (rc.right - w) / 2;
            RoundFill(dc, RECT{ x, g.y, x + w, g.y + g.h }, (hot || dragging) ? kDim : kTrack,
                      (hot || dragging) ? kDim : kTrack, w);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        ScrollGeo g = GetScrollGeo();
        if (!g.show) return 0;
        int y = GET_Y_LPARAM(lp);
        grab = (y >= g.y && y < g.y + g.h) ? y - g.y : g.h / 2;   // off the thumb: jump there
        dragging = true;
        SetCapture(h);
    }   // fallthrough: apply the position straight away
    case WM_MOUSEMOVE: {
        if (!hot) {
            hot = true;
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
            TrackMouseEvent(&t);
            InvalidateRect(h, nullptr, FALSE);
        }
        if (dragging) {
            ScrollGeo g = GetScrollGeo();
            if (g.show && g.track > g.h)
                ScrollListTo(MulDiv(GET_Y_LPARAM(lp) - grab - g.pad, g.range, g.track - g.h));
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (dragging) { dragging = false; ReleaseCapture(); InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_CAPTURECHANGED:
        dragging = false;
        return 0;
    case WM_MOUSELEAVE:
        hot = false;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_MOUSEWHEEL:
        return SendMessageW(g_list, msg, wp, lp);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static HWND MakeChild(const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
    return CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_hwnd,
                           (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
}

static void CreateControls() {
    g_search = MakeChild(WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL, IDC_SEARCH);
    g_status = MakeChild(WC_STATICW, L"", SS_RIGHT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX, IDC_STATUS);
    g_tabSongs = MakeChild(WC_BUTTONW, L"Songs", WS_TABSTOP | BS_OWNERDRAW, IDC_TAB_SONGS);
    g_tabAlbums = MakeChild(WC_BUTTONW, L"Albums", WS_TABSTOP | BS_OWNERDRAW, IDC_TAB_ALBUMS);
    g_tabArtists = MakeChild(WC_BUTTONW, L"Artists", WS_TABSTOP | BS_OWNERDRAW, IDC_TAB_ARTISTS);
    g_tabPlaylists = MakeChild(WC_BUTTONW, L"Playlists", WS_TABSTOP | BS_OWNERDRAW, IDC_TAB_PLAYLISTS);
    g_renameEdit = CreateWindowExW(0, WC_EDITW, L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 0, 0, g_hwnd,
                                   (HMENU)(INT_PTR)IDC_RENAME, GetModuleHandleW(nullptr), nullptr);   // hidden until renaming
    SendMessageW(g_renameEdit, EM_LIMITTEXT, 120, 0);
    g_back = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_BACK);        // MDL2 ChevronLeft
    g_detailTitle = MakeChild(WC_STATICW, L"", SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX, IDC_DETAIL_TITLE);
    g_playAll = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_PLAY_ALL);     // MDL2 Play
    g_shuffleBtn = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_SHUFFLE);   // MDL2 Shuffle
    g_sortBtn = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_SORT);              // sort: drawn as ICON_FILTER (three stacked lines)
    g_settings = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_SETTINGS);   // MDL2 cog

    g_list = MakeChild(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SINGLESEL | LVS_SHOWSELALWAYS |
                       LVS_NOCOLUMNHEADER, IDC_LIST);
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    LVCOLUMNW col = { LVCF_TEXT | LVCF_WIDTH | LVCF_FMT };
    col.pszText = (LPWSTR)L"Title";  col.cx = S(320); ListView_InsertColumn(g_list, 0, &col);
    col.pszText = (LPWSTR)L"Artist"; col.cx = S(180); ListView_InsertColumn(g_list, 1, &col);
    col.pszText = (LPWSTR)L"Album";  col.cx = S(200); ListView_InsertColumn(g_list, 2, &col);
    col.fmt = LVCFMT_RIGHT;
    col.pszText = (LPWSTR)L"Year";   col.cx = S(64);  ListView_InsertColumn(g_list, 3, &col);
    col.pszText = (LPWSTR)L"Length"; col.cx = S(72);  ListView_InsertColumn(g_list, 4, &col);
    ApplyRowHeight();

    g_nowPlaying = MakeChild(WC_STATICW, L"", SS_OWNERDRAW | SS_NOPREFIX | SS_NOTIFY, IDC_NOWPLAYING);   // DrawNowPlaying; click: full view
    g_time = MakeChild(WC_STATICW, L"0:00 / 0:00", SS_RIGHT, IDC_TIME);
    g_npCover = MakeChild(WC_STATICW, L"", SS_OWNERDRAW | SS_NOTIFY, IDC_NPCOVER);   // drawn in WM_DRAWITEM; click: album

    // Segoe MDL2 Assets glyphs: standard skip-back / skip-forward (triangle and bar), Play
    g_prev = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_PREV);
    g_play = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_PLAY);
    g_next = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_NEXT);
    g_more = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_MORE);   // MDL2 More (three dots)
    g_queueBtn = MakeChild(WC_BUTTONW, L"", WS_TABSTOP | BS_OWNERDRAW, IDC_QUEUE);   // MDL2 BulletedList
    for (HWND b : { g_settings, g_sortBtn, g_tabSongs, g_tabAlbums, g_tabArtists, g_tabPlaylists, g_back, g_playAll, g_shuffleBtn,
                    g_prev, g_play, g_next, g_more, g_queueBtn })
        SetWindowSubclass(b, ButtonProc, 1, 0);

    g_seek = MakeChild(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS | TBS_BOTH, IDC_SEEK);
    SendMessageW(g_seek, TBM_SETRANGEMAX, FALSE, SEEK_RANGE);
    SendMessageW(g_seek, TBM_SETPAGESIZE, 0, SEEK_RANGE / 20);
    g_vol = MakeChild(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS | TBS_BOTH, IDC_VOL);
    SendMessageW(g_vol, TBM_SETRANGEMAX, FALSE, 100);
    SendMessageW(g_vol, TBM_SETPAGESIZE, 0, 10);
    SendMessageW(g_vol, TBM_SETPOS, TRUE, g_volume);
    g_volIcon = MakeChild(WC_STATICW, L"", SS_OWNERDRAW | SS_NOTIFY, IDC_VOLICON);   // speaker, drawn in WM_DRAWITEM
    ApplyVolume();
    for (HWND tb : { g_seek, g_vol }) {
        SetWindowSubclass(tb, TrackbarProc, 1, 0);
        // no focus rectangle until the keyboard is used (Tab brings it back)
        SendMessageW(tb, WM_UPDATEUISTATE, MAKEWPARAM(UIS_SET, UISF_HIDEFOCUS), 0);
    }


    // dark themes for the common controls (Windows 10 1809+; older builds just ignore them)
    // Unthemed: every list theme draws column divider lines. Selection/hover are painted in custom draw.
    SetWindowTheme(g_list, L"", L"");
    ListView_SetBkColor(g_list, kBg);
    ListView_SetTextBkColor(g_list, CLR_NONE);
    ListView_SetTextColor(g_list, kText);
    SetWindowSubclass(g_list, ListProc, 1, 0);
    g_scroll = MakeChild(L"BagelScroll", L"", 0, 0);
    g_queuePanel = MakeChild(L"BagelQueue", L"", 0, 0);
    ShowWindow(g_queuePanel, SW_HIDE);

    // tooltips for the symbol buttons
    HWND tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP,
                               0, 0, 0, 0, g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetWindowTheme(tip, L"DarkMode_Explorer", nullptr);
    struct { HWND h; const wchar_t* t; } tips[] = {
        { g_prev, L"Previous" }, { g_play, L"Play / Pause  (Space)" },
        { g_next, L"Next" }, { g_seek, L"Seek" }, { g_vol, L"Volume" }, { g_volIcon, L"Mute / unmute" },
        { g_settings, L"Settings" }, { g_back, L"Back  (Esc)" }, { g_playAll, L"Play" }, { g_shuffleBtn, L"Shuffle play" }, { g_sortBtn, L"Sort by" }, { g_more, L"More" }, { g_queueBtn, L"Queue" } };
    for (auto& t : tips) {
        TTTOOLINFOW ti = { sizeof(ti) };
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = g_hwnd;
        ti.uId = (UINT_PTR)t.h;
        ti.lpszText = (LPWSTR)t.t;
        SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    }
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
static LRESULT OnNotify(NMHDR* nm) {
    if ((nm->idFrom == IDC_SEEK || nm->idFrom == IDC_VOL) && nm->code == NM_CUSTOMDRAW)
        return DrawTrackbar((NMCUSTOMDRAW*)nm);
    if (nm->idFrom != IDC_LIST) return 0;
    switch (nm->code) {
    case LVN_GETDISPINFOW: {
        LVITEMW& it = ((NMLVDISPINFOW*)nm)->item;
        if (it.mask & LVIF_IMAGE) it.iImage = 0;   // empty slot; covers are painted into it
        if (g_libraryMode) {   // only used for the list's own label/hit metrics; we draw the cells
            if ((it.mask & LVIF_TEXT) && it.iItem >= 0 && it.iItem < (int)g_gridView.size())
            {
                uint32_t v = g_gridView[it.iItem];
                const wchar_t* name = g_libTab == TAB_ALBUMS ? g_albums[v].name.c_str()
                                    : g_libTab == TAB_ARTISTS ? g_artists[v].name.c_str()
                                    : v == kNewTile ? L"New playlist" : g_playlists[v].name.c_str();
                lstrcpynW(it.pszText, name, it.cchTextMax);
            }
            return 0;
        }
        if (!(it.mask & LVIF_TEXT) || it.iItem < 0 || it.iItem >= (int)g_view.size()) return 0;
        uint32_t t = g_view[it.iItem];
        const Meta* m = MetaOf(t);
        switch (it.iSubItem) {
        case 0: DisplayTitle(t, it.pszText, it.cchTextMax); break;
        case 1: lstrcpynW(it.pszText, m ? m->artist : L"", it.cchTextMax); break;
        case 2: lstrcpynW(it.pszText, m ? m->album : L"", it.cchTextMax); break;
        case 3:
            if (m && m->year) swprintf(it.pszText, it.cchTextMax, L"%u", (unsigned)m->year);
            else it.pszText[0] = 0;
            break;
        case 4:
            if (m && m->seconds) FormatTime(m->seconds, it.pszText, it.cchTextMax);
            else it.pszText[0] = 0;
            break;
        }
        return 0;
    }
    case NM_RCLICK:   // song rows (grid right-clicks are handled in ListProc)
        if (!g_libraryMode) ShowSongMenu(((NMITEMACTIVATE*)nm)->iItem);
        return 0;
    case NM_CLICK: {   // one click plays a song; on the playing song it starts it over (grid: see ListProc)
        int row = ((NMITEMACTIVATE*)nm)->iItem;
        if (g_libraryMode || row < 0) return 0;
        if (row == CurrentRow() && g_loaded) {
            SeekTo(0);
            if (g_engine->IsPaused()) { g_engine->Play(); PlayTimers(true); }
            UpdatePosition();
            UpdatePlayButton();
        } else {
            PlayRow(row);
        }
        return 0;
    }
    case LVN_ITEMACTIVATE:   // Enter or double-click; the click before a double-click already started it
        if (g_libraryMode) OpenGridItem(ListView_GetNextItem(g_list, -1, LVNI_SELECTED), true);   // grid clicks never get here
        else if (ListView_GetNextItem(g_list, -1, LVNI_SELECTED) != CurrentRow()) PlaySelectedOrFirst();
        return 0;
    case NM_CUSTOMDRAW: {
        NMLVCUSTOMDRAW* cd = (NMLVCUSTOMDRAW*)nm;
        int i = (int)cd->nmcd.dwItemSpec;
        if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
            bool selected = ListView_GetItemState(g_list, i, LVIS_SELECTED) != 0;
            if (g_libraryMode) {
                DrawGridCell(cd->nmcd.hdc, i, selected, i == g_hotRow);
                return CDRF_SKIPDEFAULT;
            }
            // rounded selection / hover pill instead of the classic square highlight and focus box
            cd->nmcd.uItemState &= ~(CDIS_SELECTED | CDIS_FOCUS | CDIS_HOT);
            bool current = i == CurrentRow();
            // only the hovered row is filled: the clicked row keeps no highlight after the pointer leaves
            if (i == g_hotRow || current) {   // the playing row gets a red outline
                RECT r;
                ListView_GetItemRect(g_list, i, &r, LVIR_BOUNDS);
                InflateRect(&r, 0, -S(2));
                COLORREF fill = i == g_hotRow ? kRowHot : kBg;
                RoundFill(cd->nmcd.hdc, r, fill, current ? kAccent : fill, S(10));
            }
            cd->clrText = kText;
            cd->clrTextBk = CLR_NONE;
            return CDRF_NOTIFYSUBITEMDRAW | CDRF_NOTIFYPOSTPAINT;
        }
        if (cd->nmcd.dwDrawStage == (CDDS_SUBITEM | CDDS_ITEMPREPAINT) && i < (int)g_view.size()) {
            // playing track: bold title with sound bars before it (outline drawn in item pre-paint)
            bool current = i == CurrentRow();
            HDC dc = cd->nmcd.hdc;
            cd->nmcd.uItemState &= ~(CDIS_SELECTED | CDIS_FOCUS | CDIS_HOT);
            cd->clrText = kText;
            cd->clrTextBk = CLR_NONE;
            SelectObject(dc, current ? g_fontBold : g_font);
            if (cd->iSubItem != 0) return CDRF_NEWFONT;
            // Title column drawn by us: with tall rows the list would word-wrap long titles onto two lines
            RECT r;
            ListView_GetItemRect(g_list, i, &r, LVIR_LABEL);
            r.left += S(4);
            r.right -= S(6);
            if (current) {
                DrawEq(dc, EqRect(i), g_engine && g_loaded && !g_engine->IsPaused());
                r.left += S(22);
            }
            wchar_t title[260];
            DisplayTitle(g_view[i], title, 260);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, cd->clrText);
            DrawTextW(dc, title, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            return CDRF_SKIPDEFAULT;
        }
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPOSTPAINT && i < (int)g_view.size()) {
            DrawThumb(cd->nmcd.hdc, i, i == g_hotRow ? kRowHot : kBg);
        }
        return CDRF_DODEFAULT;
    }
    }
    return 0;
}

static void OnMediaEvent(DWORD ev) {
    switch (ev) {
    case MF_MEDIA_ENGINE_EVENT_ENDED:
        g_errorStreak = 0;   // (looping a single track never ends: the engine's own loop restarts it)
        if (g_sleepMin == kSleepEndOfTrack) { g_sleepMin = 0; ApplyLoop(); PlaybackIdle(); }   // sleep timer: stop here
        else if (!PlayRelative(+1)) PlaybackIdle();
        break;
    case MF_MEDIA_ENGINE_EVENT_ERROR: {
        wchar_t title[260] = L"", buf[400];
        if (g_cur >= 0) DisplayTitle(g_cur, title, 260);
        swprintf(buf, 400, L"Can't play “%s” — skipped", title);
        SetStatus(buf);
        if (++g_errorStreak >= 5 || !PlayRelative(+1)) { g_loaded = false; PlaybackIdle(); }
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_PLAYING:
        g_errorStreak = 0;
        // fallthrough
    case MF_MEDIA_ENGINE_EVENT_PAUSE:
        UpdatePlayButton();
        if (ev == MF_MEDIA_ENGINE_EVENT_PAUSE) PlayTimers(false);
        UpdatePosition();
        break;
    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
        UpdatePosition();
        break;
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        g_dpi = GetDpiForWindow(hwnd);
        CreateFonts();
        CreateControls();
        ApplyFonts();
        SetGlobalKey(g_keyGlobal);   // held by another app: it just does nothing until changed in Keybinds
        return 0;
    }
    case WM_SIZE: {   // minimized: no layout, and the display timers stop (PlayTimers skips them meanwhile)
        static bool minimized = false;
        if (wp == SIZE_MINIMIZED) {
            minimized = true;
            KillTimer(hwnd, IDT_POS);
            KillTimer(hwnd, IDT_EQ);
            return 0;
        }
        Layout(LOWORD(lp), HIWORD(lp));
        if (minimized) {
            minimized = false;
            if (g_engine && g_loaded && !g_engine->IsPaused()) PlayTimers(true);
            UpdatePosition();
        }
        return 0;
    }
    case WM_PAINT: {   // rounded frame around the search edit, with a magnifier glyph
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (g_fullView) PaintFullView(dc);   // or, in the full view, the big cover, title and artist
        else {
            RoundFill(dc, g_searchBox, kEditBg, GetFocus() == g_search ? kAccent : kEditBg, S(12));
            RECT icon = { g_searchBox.left, g_searchBox.top, g_searchBox.left + S(34), g_searchBox.bottom };
            DrawShapeIcon(dc, icon, ICON_SEARCH, kDim);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN: {   // clicks on the search frame's padding focus the edit
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (PtInRect(&g_searchBox, pt)) SetFocus(g_search);
        return 0;
    }
    case WM_MOUSEWHEEL:   // reaches the main window (the focus in the full view): scroll the queue panel
        if (g_fullView && IsWindowVisible(g_queuePanel)) SendMessageW(g_queuePanel, WM_MOUSEWHEEL, wp, lp);
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)lp)->ptMinTrackSize = { S(560), S(340) };
        return 0;
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        CreateFonts();
        ApplyFonts();
        ApplyRowHeight();
        ClearThumbs();
        RECT* r = (RECT*)lp;
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        UpdateStatus();   // the count's width was measured at the old DPI (re-lays out if it changes)
        return 0;
    }
    case WM_SETCURSOR:
        if ((HWND)wp == g_volIcon || (((HWND)wp == g_npCover || (HWND)wp == g_nowPlaying) && g_cur >= 0)) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
        break;
    case WM_DRAWITEM:
        if (((DRAWITEMSTRUCT*)lp)->CtlType == ODT_BUTTON) {
            // Drawn off-screen and copied in one blit: drawn straight to the screen, the background fill
            // showed for a frame before the pill/circle (RoundFill flushes GDI), so buttons flickered on click.
            DRAWITEMSTRUCT di = *(DRAWITEMSTRUCT*)lp;
            RECT r = di.rcItem;
            int bw = r.right - r.left, bh = r.bottom - r.top;
            HDC mem = CreateCompatibleDC(di.hDC);
            HBITMAP bmp = CreateCompatibleBitmap(di.hDC, bw, bh);
            HGDIOBJ old = SelectObject(mem, bmp);
            di.hDC = mem;
            di.rcItem = { 0, 0, bw, bh };
            DrawButton(&di);
            BitBlt(((DRAWITEMSTRUCT*)lp)->hDC, r.left, r.top, bw, bh, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
            return TRUE;
        }
        if (((DRAWITEMSTRUCT*)lp)->hwndItem == g_nowPlaying) { DrawNowPlaying((DRAWITEMSTRUCT*)lp); return TRUE; }
        if (((DRAWITEMSTRUCT*)lp)->hwndItem == g_npCover) {   // playing song's cover
            const DRAWITEMSTRUCT* di = (DRAWITEMSTRUCT*)lp;
            if (g_cur >= 0) DrawCover(di->hDC, di->rcItem, (uint32_t)g_cur, true, 0, kBg);
            else FillSolid(di->hDC, di->rcItem, kBg);   // file gone since it started
            return TRUE;
        }
        if (((DRAWITEMSTRUCT*)lp)->hwndItem == g_volIcon) {
            const DRAWITEMSTRUCT* di = (DRAWITEMSTRUCT*)lp;
            FillSolid(di->hDC, di->rcItem, kBg);
            DrawShapeIcon(di->hDC, di->rcItem, (g_muted || g_volume == 0) ? ICON_MUTE
                          : g_volume < 34 ? ICON_VOL1 : g_volume < 67 ? ICON_VOL2 : ICON_VOL3, kDim);
            return TRUE;
        }
        break;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id >= IDM_SORT_BASE && id < IDM_SORT_BASE + ORDER_COUNT) {
            // a sort keeps the direction chosen with the switch below the keys
            int key = id - IDM_SORT_BASE;
            int curKey = g_libraryMode ? g_gridSort[g_libTab] : g_sortKey;
            bool rev = g_libraryMode ? g_gridRev[g_libTab] : g_sortReverse;
            if (key != curKey) SetSort(key, rev);
            return 0;
        }
        if (id == IDM_SORT_DIR) { SetSort(g_libraryMode ? g_gridSort[g_libTab] : g_sortKey, lp != 0); return 0; }
        if (id >= IDM_ADDTO_BASE && id < IDM_ADDTO_BASE + (int)g_playlists.size() && g_ctxTrack >= 0) {
            g_playlists[id - IDM_ADDTO_BASE].paths.push_back(g_lib->Path(g_ctxTrack));
            SavePlaylists();
            if (g_openKind == OPEN_PLAYLIST && g_openIndex == id - IDM_ADDTO_BASE) RebuildView();
            return 0;
        }
        if (id == IDM_ADDTO_NEW && g_ctxTrack >= 0) { NewPlaylist(g_ctxTrack); return 0; }
        if (id == IDM_QUEUE_ADD && g_ctxTrack >= 0) { g_queue.push_back(g_lib->Path(g_ctxTrack)); return 0; }
        if (id == IDM_PL_REMOVE && g_openKind == OPEN_PLAYLIST && g_ctxEntry >= 0) {
            auto& paths = g_playlists[g_openIndex].paths;
            if (g_ctxEntry < (int)paths.size()) paths.erase(paths.begin() + g_ctxEntry);
            SavePlaylists();
            RebuildView();
            return 0;
        }
        if (id >= IDM_REMOVE_BASE && id < IDM_REMOVE_BASE + (int)g_folders.size()) {
            // the folder rows look like any other item, and removing one rescans: ask first
            std::vector<PopupItem> confirm = { { 0, L"Remove “" + g_folders[id - IDM_REMOVE_BASE] + L"” from the library?", PI_HEADER },
                                               { id, L"Remove" }, { 0, L"Cancel" } };
            if (ShowPopup(g_settings, std::move(confirm), false) != id) return 0;
            g_folders.erase(g_folders.begin() + (id - IDM_REMOVE_BASE));
            SaveSettings();
            StartScan();
            return 0;
        }
        switch (id) {
        case IDC_ADD: AddFolders(); break;
        case IDC_SETTINGS: ShowSettingsMenu(); break;
        case IDC_SORT: ShowSortMenu(); break;
        // IDC_HOME / IDC_LIBRARY have no buttons any more; kept for test scripts (Songs tab / a grid tab)
        case IDC_HOME: case IDC_TAB_SONGS: SetLibTab(TAB_SONGS); break;
        case IDC_LIBRARY: SetLibTab(g_libTab == TAB_SONGS ? TAB_ALBUMS : g_libTab); break;
        case IDC_PLAY_ALL: PlayOpenList(false); break;
        case IDC_SHUFFLE: PlayOpenList(true); break;
        case IDC_TAB_ALBUMS: SetLibTab(TAB_ALBUMS); break;
        case IDC_TAB_ARTISTS: SetLibTab(TAB_ARTISTS); break;
        case IDC_TAB_PLAYLISTS: SetLibTab(TAB_PLAYLISTS); break;
        case IDC_MORE: ShowMoreMenu(); RefreshQueuePanel(); break;   // autoplay / loop change the panel
        case IDC_QUEUE: ShowQueueMenu(); RefreshQueuePanel(); break;
        case IDC_RENAME:
            if (HIWORD(wp) == EN_KILLFOCUS) EndRename(true);   // clicking away keeps the new name
            break;
        case IDC_BACK:   // out of the full view, else back to the tab the page was opened from
            if (g_fullView) SetFullView(false);
            else SetLibTab(g_libTab);
            break;
        case IDC_NOWPLAYING:
            if (HIWORD(wp) == STN_CLICKED) SetFullView(true);
            break;
        case IDC_NPCOVER:
            if (HIWORD(wp) == STN_CLICKED) OpenCurrentAlbum();
            break;
        case IDC_VOLICON:   // a quick second click arrives as STN_DBLCLK
            if (HIWORD(wp) == STN_CLICKED || HIWORD(wp) == STN_DBLCLK) { g_muted = !g_muted; ApplyVolume(); ShowVolume(); }
            break;
        case IDM_RESCAN: StartScan(); break;
        case IDM_UPDATE: CheckForUpdates(); break;
        case IDC_PLAY: TogglePlay(); break;
        case IDC_PREV: PlayPrev(); break;
        case IDC_NEXT: PlayRelative(+1); break;
        case IDC_SEARCH:
            if (HIWORD(wp) == EN_CHANGE) SetTimer(hwnd, IDT_SEARCH, 120, nullptr);  // debounce
            else if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS) InvalidateRect(hwnd, &g_searchBox, TRUE);
            break;
        case IDOK:  // Enter (via IsDialogMessage)
            if (GetFocus() == g_renameEdit) {
                EndRename(true);
            } else if (GetFocus() == g_search) {
                KillTimer(hwnd, IDT_SEARCH);
                RebuildView();
                if (g_libraryMode) OpenGridItem(!g_gridView.empty() && g_gridView[0] == kNewTile ? 1 : 0, true);
                else PlayRow(0);
            } else if (GetFocus() == g_list) {
                if (g_libraryMode) OpenGridItem(ListView_GetNextItem(g_list, -1, LVNI_SELECTED), true);
                else PlaySelectedOrFirst();
            }
            break;
        case IDCANCEL:  // Esc clears the search, then steps back from an open album to the grid
            if (GetFocus() == g_renameEdit) EndRename(false);
            else if (g_fullView) SetFullView(false);
            else if (GetWindowTextLengthW(g_search) > 0) SetWindowTextW(g_search, L"");
            else if (g_openKind != OPEN_NONE) SetLibTab(g_libTab);
            break;
        }
        return 0;
    }
    case WM_NOTIFY:
        return OnNotify((NMHDR*)lp);
    case WM_CTLCOLORSTATIC: {   // labels and trackbar backgrounds
        HDC dc = (HDC)wp;
        HWND c = (HWND)lp;
        SetTextColor(dc, (c == g_status || c == g_time || c == g_volIcon) ? kDim : kText);
        SetBkColor(dc, kBg);
        return (LRESULT)g_bgBrush;
    }
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)wp, kText);
        SetBkColor((HDC)wp, kEditBg);
        return (LRESULT)g_editBrush;
    case WM_HSCROLL: {
        HWND src = (HWND)lp;
        int code = LOWORD(wp);
        if (src == g_vol) {
            g_volume = (int)SendMessageW(g_vol, TBM_GETPOS, 0, 0);
            g_muted = false;   // moving the slider unmutes
            ApplyVolume();
            ShowVolume();
        } else if (src == g_seek && g_engine && g_loaded) {
            int pos = (int)SendMessageW(g_seek, TBM_GETPOS, 0, 0);
            double dur = g_engine->GetDuration();
            if (code == TB_THUMBTRACK) {
                g_dragging = true;
                ShowTime(dur * pos / SEEK_RANGE, dur);
            } else if (code == TB_ENDTRACK) {
                g_dragging = false;
                if (dur > 0 && dur < 1e7) SeekTo(dur * pos / SEEK_RANGE);
                UpdatePosition();
                if (GetFocus() == g_seek) SetFocus(g_fullView ? hwnd : g_list);   // keys never land on the bar
            }
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == IDT_POS) {
            if (!IsIconic(hwnd)) UpdatePosition();
            // next tick just after the next whole second (at most 250 ms away), so the seconds change evenly
            if (g_engine && g_loaded) {
                double cur = g_seekTarget >= 0 ? g_seekTarget : g_engine->GetCurrentTime();
                int ms = 1000 - (int)(fmod(std::max(0.0, cur), 1.0) * 1000) + 15;
                SetTimer(hwnd, IDT_POS, (UINT)std::min(250, std::max(15, ms % 250 ? ms % 250 : 250)), nullptr);
            }
        }
        else if (wp == IDT_EQ) {   // repaint just the bars, and only when they're on screen
            g_eqTick++;
            int row = CurrentRow();
            if (row >= 0 && !g_libraryMode && !IsIconic(hwnd)) {
                // Paint the bars straight onto the list: invalidating them made the list redraw the whole
                // row (pill, cover corners, outline) 12 times a second, about half of Bagel's CPU while playing.
                RECT r = EqRect(row), client;
                GetClientRect(g_list, &client);
                if (r.bottom > client.top && r.top < client.bottom) {   // row on screen
                    HDC dc = GetDC(g_list);
                    DrawEq(dc, r, true, row == g_hotRow ? kRowHot : kBg);
                    ReleaseDC(g_list, dc);
                }
            }
        }
        else if (wp == IDT_SEARCH) { KillTimer(hwnd, IDT_SEARCH); RebuildView(); }
        else if (wp == IDT_VOLPCT) {
            KillTimer(hwnd, IDT_VOLPCT);
            g_volShowing = false;
            UpdatePosition();
            if (!g_loaded && g_cur < 0) Relayout();   // hide it from beside the track count
        }
        else if (wp == IDT_SLEEP) {   // sleep timer ran out: pause
            KillTimer(hwnd, IDT_SLEEP);
            g_sleepMin = 0;
            if (g_engine && g_loaded && !g_engine->IsPaused()) { g_engine->Pause(); UpdatePlayButton(); }
        }
        return 0;
    case WM_HOTKEY:
        switch (wp) {
        case HK_PLAYPAUSE: case HK_GLOBAL: TogglePlay(); break;
        case HK_NEXT: PlayRelative(+1); break;
        case HK_PREV: PlayPrev(); break;
        case HK_STOP: StopPlayback(); break;
        }
        return 0;
    case WM_APPCOMMAND:
        switch (GET_APPCOMMAND_LPARAM(lp)) {
        case APPCOMMAND_MEDIA_PLAY_PAUSE: TogglePlay(); return TRUE;
        case APPCOMMAND_MEDIA_NEXTTRACK: PlayRelative(+1); return TRUE;
        case APPCOMMAND_MEDIA_PREVIOUSTRACK: PlayPrev(); return TRUE;
        case APPCOMMAND_MEDIA_STOP: StopPlayback(); return TRUE;
        }
        break;
    case WM_APP_MEDIA:
        OnMediaEvent((DWORD)wp);
        return 0;
    case WM_APP_SCANPROG:
        if ((LONG)wp == g_scanGen) {
            wchar_t buf[128];
            swprintf(buf, 128, L"Scanning… %Id tracks found", (INT_PTR)lp);
            SetStatus(buf);
        }
        return 0;
    case WM_APP_SCANDONE: {
        Library* lib = (Library*)lp;
        if ((LONG)wp != g_scanGen) { ReleaseLib(lib); return 0; }
        if (g_popWnd) DestroyWindow(g_popWnd);   // its rows / g_ctxTrack hold track indices of the old library
        Library* old = g_lib;
        g_lib = lib;
        g_libGen = lib->gen;
        ClearThumbs();
        g_scanning = false;
        g_cur = g_curPath.empty() ? -1 : FindTrack(g_curPath);   // re-locate the playing track in the new library
        g_listPos = -1;   // g_view still holds old-library indices; FillSongView falls back to g_cur
        BuildAlbums();   // album track indices belonged to the old library
        if (g_libraryMode) FillSongView(L"");   // the song list behind the grid, which Next keeps using
        RebuildView();
        ReleaseLib(old);
        SetNowPlaying();
        UpdatePlayerBar();   // the playing file may be gone
        return 0;
    }
    case WM_APP_META:
        if ((LONG)wp == g_libGen) {
            InvalidateRect(g_list, nullptr, FALSE);
            if (g_fullView) InvalidateRect(g_queuePanel, nullptr, FALSE);   // titles in the queue panel
            uint32_t done = (uint32_t)lp;
            if (g_cur >= 0 && (uint32_t)g_cur < done && (uint32_t)g_cur + 64 >= done) SetNowPlaying();   // its batch
            bool finished = done == g_lib->tracks.size();
            // albums fill in as tags arrive; grouping walks every track, so the step grows with progress
            if ((g_libraryMode || g_openKind != OPEN_NONE) &&
                (finished || done >= g_albumsAt + std::max<uint32_t>(1024, g_albumsAt / 4))) {
                BuildAlbums();
                RebuildView();
            } else if (finished && (GetWindowTextLengthW(g_search) > 0 || g_sortKey != ORDER_DEFAULT)) {
                RebuildView();
            } else {
                UpdateStatus();
            }
        }
        return 0;
    case WM_APP_UPDATE: {
        std::wstring* tag = (std::wstring*)lp;
        OnUpdateChecked(std::move(*tag));
        delete tag;
        return 0;
    }
    case WM_APP_THUMB: {
        ThumbResult* r = (ThumbResult*)lp;
        if (r->key & kFullArtFlag) {   // the full view's big cover
            if (r->gen == g_libGen && g_fullView && (int32_t)(r->key & ~kFullArtFlag) == g_fullArtTrack && !g_fullArt) {
                g_fullArt = r->bmp;
                r->bmp = nullptr;
                InvalidateRect(hwnd, &g_fullCover, FALSE);
            }
            if (r->bmp) DeleteObject(r->bmp);
            delete r;
            return 0;
        }
        Thumb* th = FindThumb(r->key);
        if (r->gen == g_libGen && th && !th->bmp && r->bmp) {
            th->bmp = r->bmp;
            BITMAP bm;
            if (GetObjectW(r->bmp, sizeof(bm), &bm)) g_thumbBytes += (size_t)bm.bmWidthBytes * abs(bm.bmHeight);
            r->bmp = nullptr;
            if (r->key & 1) { if (g_libraryMode) InvalidateRect(g_list, nullptr, FALSE); }
            else RedrawRow(ViewPosOf((int32_t)(r->key >> 1)));
            if ((r->key & 1) && (int32_t)(r->key >> 1) == g_cur) {
                InvalidateRect(g_npCover, nullptr, FALSE);
                if (g_fullView && !g_fullArt) InvalidateRect(hwnd, &g_fullCover, FALSE);   // stand-in until the big one comes
            }
            if (g_fullView) InvalidateRect(g_queuePanel, nullptr, FALSE);
            if (g_popWnd) InvalidateRect(g_popWnd, nullptr, FALSE);   // queue popup covers
        }
        if (r->bmp) DeleteObject(r->bmp);
        delete r;
        return 0;
    }
    case WM_CLOSE:
        SaveSettings();
        DestroyWindow(hwnd);
        return 0;
    case WM_ENDSESSION:   // logoff / shutdown ends the process without WM_CLOSE
        if (wp) SaveSettings();
        return 0;
    case WM_DESTROY:
        InterlockedIncrement(&g_scanGen);   // cancel any running scan / tag reading
        // empty the thumbnail queue now: static destructors run at exit while ThumbThread may still look at it
        ClearThumbs();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

#ifdef BAGEL_SELFTEST
// build.ps1 -test: checks the code that keeps user data. Exit code = number of failed checks.
static int SelfTest() {
    int failed = 0;
    auto check = [&](bool ok) { failed += !ok; };
    // the folder skip list applies on a drive root only (AppData everywhere)
    check(IsSkippedDir(L"Windows", true) && IsSkippedDir(L"recovery", true));
    check(!IsSkippedDir(L"Recovery", false) && !IsSkippedDir(L"Windows", false));
    check(IsSkippedDir(L"AppData", false) && !IsSkippedDir(L"Music", true));
    // playlists survive a save and load through a real file, including a name starting with '#'
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    std::wstring path = std::wstring(dir) + L"bagel-selftest.txt";
    std::vector<Playlist> in = { { L"#Rock", { L"C:\\Music\\a.mp3", L"C:\\Music\\é.flac", L"C:\\Music\\a.mp3" } },
                                 { L"Empty", {} } };
    WriteUtf8File(path, PlaylistsText(in));
    std::vector<Playlist> out = ParsePlaylists(ReadUtf8Lines(path));
    check(out.size() == in.size());
    for (size_t i = 0; i < out.size() && i < in.size(); i++)
        check(out[i].name == in[i].name && out[i].paths == in[i].paths);
    check(GetFileAttributesW((path + L".tmp").c_str()) == INVALID_FILE_ATTRIBUTES);   // temp file swapped in
    // a UTF-8 BOM (Notepad) doesn't stick to the first line
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD w;
    static const char bomText[] = "\xEF\xBB\xBFvolume=5\r\nx";
    WriteFile(h, bomText, sizeof(bomText) - 1, &w, nullptr);
    CloseHandle(h);
    std::vector<std::wstring> lines = ReadUtf8Lines(path);
    check(lines.size() == 2 && lines[0] == L"volume=5" && lines[1] == L"x");
    DeleteFileW(path.c_str());
    // queue after the popup: reorder + × keeps the hidden tail; a song ending meanwhile drops the front
    std::vector<std::wstring> q = { L"a", L"b", L"c", L"d", L"e" };
    int play;
    check(ReorderQueue(q, 5, { 2, 0 }, 3, 0, &play) == std::vector<std::wstring>{ L"c", L"a", L"d", L"e" } && play == 1);
    check(ReorderQueue(q, 4, { 1, 0, 2 }, 3, 0, &play) == std::vector<std::wstring>{ L"b", L"c", L"d", L"e" } && play == -1);
    check(ReorderQueue(q, 0, { 0, 1, 2 }, 3, -1, &play).empty() && play == -1);   // every entry played
    check(ReorderQueue(q, 5, { 4, 3, 2, 1, 0 }, 8, 4, &play) == std::vector<std::wstring>{ L"e", L"d", L"c", L"b", L"a" } && play == 0);
    // SortIds: sorted and stable, at every length around the insertion-sort cutoff and well past it
    uint32_t rnd = 7;
    for (size_t n : { 0, 1, 2, 12, 13, 25, 1000, 5003 }) {
        std::vector<uint32_t> key(n);
        for (uint32_t& k : key) { rnd = rnd * 1103515245u + 12345u; k = (rnd >> 16) % 50; }   // many ties
        std::vector<uint32_t> ids = Iota(n);
        SortIds(ids, [&](uint32_t a, uint32_t b) { return Cmp3(key[a], key[b]); });
        bool ok = ids.size() == n;
        for (size_t i = 1; i < ids.size(); i++)
            ok = ok && (key[ids[i - 1]] < key[ids[i]] || (key[ids[i - 1]] == key[ids[i]] && ids[i - 1] < ids[i]));
        check(ok);
    }
    // HashIndex: finds every key through growth; erasing (with probe runs wrapping the table's end)
    // leaves the others findable
    {
        std::vector<uint32_t> keys;
        HashIndex hi;
        auto slot = [&](uint32_t k) -> uint32_t& { return hi.Find(k * 7u, [&](uint32_t id) { return keys[id] == k; }); };
        auto hashOf = [&](uint32_t id) { return keys[id] * 7u; };
        for (uint32_t k = 0; k < 3000; k++) {
            slot(k) = (uint32_t)keys.size();
            keys.push_back(k);
            hi.Added(hashOf);
        }
        bool ok = hi.slots.size() >= 6000;
        for (uint32_t k = 0; k < 3000; k++) ok = ok && slot(k) == k;
        for (uint32_t k = 0; k < 3000; k += 3) hi.Erase(slot(k), hashOf);
        for (uint32_t k = 0; k < 3000; k++) ok = ok && slot(k) == (k % 3 ? k : HashIndex::kEmpty);
        check(ok && hi.used == 2000);
        HashIndex small;   // every key homes to the last slot: its run wraps to the front
        std::vector<uint32_t> ids;
        auto at = [&](uint32_t k) -> uint32_t& { return small.Find(63, [&](uint32_t id) { return ids[id] == k; }); };
        for (uint32_t k = 0; k < 5; k++) { at(k) = k; ids.push_back(k); small.Added([](uint32_t) { return 63u; }); }
        small.Erase(at(1), [](uint32_t) { return 63u; });
        check(at(0) == 0 && at(1) == HashIndex::kEmpty && at(2) == 2 && at(3) == 3 && at(4) == 4);
    }
    // Permute: the same result as building a reordered copy
    {
        bool ok = true;
        for (size_t n : { 0, 1, 2, 7, 100 }) {
            std::vector<uint32_t> order = Iota(n), v(n), copy(n);
            for (size_t i = n; i > 1; i--) { rnd = rnd * 1103515245u + 12345u; std::swap(order[i - 1], order[(rnd >> 16) % i]); }
            for (size_t i = 0; i < n; i++) v[i] = (uint32_t)(i * 10);
            for (size_t i = 0; i < n; i++) copy[i] = v[order[i]];
            Permute(v, order);
            ok = ok && v == copy;
        }
        check(ok);
    }
    // Against obviously correct references, on many random inputs: SortIds must give exactly what a
    // stable insertion sort gives, and HashIndex must agree with a plain "is it there" array through
    // random adds and erases (keys clustered on few hashes, so probe runs collide and wrap).
    {
        bool ok = true;
        for (int round = 0; round < 300 && ok; round++) {
            rnd = rnd * 1103515245u + 12345u;
            size_t n = (rnd >> 16) % 300;
            uint32_t range = 1 + (rnd >> 8) % 40;
            std::vector<uint32_t> key(n);
            for (uint32_t& k : key) { rnd = rnd * 1103515245u + 12345u; k = (rnd >> 16) % range; }
            std::vector<uint32_t> ids = Iota(n), ref = Iota(n);
            SortIds(ids, [&](uint32_t a, uint32_t b) { return Cmp3(key[a], key[b]); });
            for (size_t i = 1; i < n; i++)   // reference: stable insertion sort
                for (size_t j = i; j > 0 && key[ref[j - 1]] > key[ref[j]]; j--) std::swap(ref[j - 1], ref[j]);
            ok = ids == ref;
        }
        check(ok);
        std::vector<uint32_t> keys;          // id -> key
        std::vector<int> idOf(500, -1);      // the reference: key -> id, -1 = absent
        HashIndex hi;
        auto hashOf = [&](uint32_t id) { return keys[id] % 37; };
        auto slot = [&](uint32_t k) -> uint32_t& { return hi.Find(k % 37, [&](uint32_t id) { return keys[id] == k; }); };
        for (int step = 0; step < 20000 && ok; step++) {
            rnd = rnd * 1103515245u + 12345u;
            uint32_t k = (rnd >> 16) % 500;
            uint32_t& s = slot(k);
            ok = (s == HashIndex::kEmpty) == (idOf[k] < 0) && (idOf[k] < 0 || s == (uint32_t)idOf[k]);
            if (s == HashIndex::kEmpty) {
                s = (uint32_t)keys.size();
                idOf[k] = (int)keys.size();
                keys.push_back(k);
                hi.Added(hashOf);
            } else if ((rnd >> 8) & 1) {
                hi.Erase(s, hashOf);
                idOf[k] = -1;
            }
        }
        for (uint32_t k = 0; k < 500 && ok; k++)
            ok = slot(k) == (idOf[k] < 0 ? HashIndex::kEmpty : (uint32_t)idOf[k]);
        check(ok);
    }
    return failed;
}
#endif

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
#ifdef BAGEL_SELFTEST
    return SelfTest();
#endif
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;

    Gdiplus::GdiplusStartupInput gdipIn;
    ULONG_PTR gdipToken;
    Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr);   // left running until the process exits

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    DeleteFileW((ExePath() + L".old").c_str());   // left by the last update (see OnUpdateChecked)
    InitSettingsPath();
    bool firstRun = !g_settingsPath.empty() && GetFileAttributesW(g_settingsPath.c_str()) == INVALID_FILE_ATTRIBUTES;
    LoadSettings();
    LoadPlaylists();
    if (firstRun) {   // no settings yet: library = every fixed drive (system folders are skipped by the scan)
        DWORD drives = GetLogicalDrives();
        for (int i = 0; i < 26; i++) {
            wchar_t root[4] = { wchar_t(L'A' + i), L':', L'\\', 0 };
            if ((drives & (1u << i)) && GetDriveTypeW(root) == DRIVE_FIXED) g_folders.push_back(root);
        }
        SaveSettings();
    }
    g_bgBrush = CreateSolidBrush(kBg);
    g_editBrush = CreateSolidBrush(kEditBg);

    InitializeCriticalSection(&g_thumbLock);
    g_thumbWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE th = CreateThread(nullptr, 0, ThumbThread, nullptr, 0, nullptr);
    if (th) { SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(th); }

    WNDCLASSEXW sc = { sizeof(sc) };
    sc.lpfnWndProc = ScrollProc;
    sc.hInstance = inst;
    sc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    sc.lpszClassName = L"BagelScroll";
    RegisterClassExW(&sc);
    sc.lpfnWndProc = QueueProc;
    sc.lpszClassName = L"BagelQueue";
    RegisterClassExW(&sc);

    WNDCLASSEXW pc = { sizeof(pc) };
    pc.style = CS_DROPSHADOW;
    pc.lpfnWndProc = PopupProc;
    pc.hInstance = inst;
    pc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pc.lpszClassName = L"BagelPopup";
    RegisterClassExW(&pc);

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_bgBrush;
    wc.lpszClassName = L"BagelMain";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

    UINT sysDpi = GetDpiForSystem();
    HWND hwnd = CreateWindowExW(WS_EX_CONTROLPARENT, wc.lpszClassName, L"Bagel Player", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(960, sysDpi, 96), MulDiv(640, sysDpi, 96),
                                nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    COLORREF caption = kBg;   // title bar blends into the window (Windows 11)
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
    COLORREF noBorder = 0xFFFFFFFE;   // DWMWA_COLOR_NONE: no accent-coloured outline when active
    DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &noBorder, sizeof(noBorder));
    int corners = 2;          // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corners, sizeof(corners));

    if (!InitEngine()) {
        MessageBoxW(hwnd, L"Could not initialise Media Foundation audio playback.", kAppName, MB_ICONERROR);
    } else {
        ApplyVolume();
    }

    ShowWindow(hwnd, show);
    SetFocus(g_list);
    UpdateWindow(hwnd);
    UpdateStatus();
    if (!g_folders.empty()) StartScan();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            HWND focus = GetFocus();
            bool ctrl = GetKeyState(VK_CONTROL) < 0;
            if (msg.wParam == VK_SPACE && focus != g_search && focus != g_renameEdit && !ctrl) { TogglePlay(); continue; }
            if (g_keyLocal && msg.wParam == g_keyLocal && focus != g_search && focus != g_renameEdit && !ctrl) { TogglePlay(); continue; }
            if (ctrl && msg.wParam == 'F') {   // leaves the full view: the search box is hidden there
                SetFullView(false);
                SetFocus(g_search);
                SendMessageW(g_search, EM_SETSEL, 0, -1);
                continue;
            }
            // Left / Right skip 5 s wherever the focus is (not while typing), so the seek bar never takes them
            if ((msg.wParam == VK_LEFT || msg.wParam == VK_RIGHT) && focus != g_search && focus != g_renameEdit && !ctrl &&
                g_engine && g_loaded) { SeekBy(msg.wParam == VK_LEFT ? -5 : 5); continue; }
            // Up / Down: volume ±5% the same way (the song list no longer moves its selection with them)
            if ((msg.wParam == VK_UP || msg.wParam == VK_DOWN) && focus != g_search && focus != g_renameEdit && !ctrl) {
                StepVolume(msg.wParam == VK_UP ? 5 : -5);
                continue;
            }
        }
        if (IsDialogMessageW(hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_engine) { g_engine->Shutdown(); g_engine->Release(); }
    MFShutdown();
    if (g_relaunch) {
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi;
        if (CreateProcessW(ExePath().c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    CoUninitialize();
    return 0;
}
