// read_image_tool.cpp - Decision kernels of the read_image built-in tool.
//
// See read_image_tool.h for the plan / Python source-of-truth map. Every
// string literal below is a byte-exact port of the referenced Python code;
// changes MUST be cross-checked against the source of truth, not invented
// here.

#include "builtin_tools/read_image_tool.h"
#include <runtime/fs/atomic_file.h>
#include <runtime/fs/fs_types.h>
#include <runtime/fs/keyed_lock.h>
#include <runtime/fs/path_key.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace kimix::builtin_tools::read_image {

namespace src_builtin_tools_read_image_tool {

// -------------------------------------------------------------------------
// Small byte/order helpers (all bounds-checked by callers)
// -------------------------------------------------------------------------

inline uint16_t be_u16(const uint8_t *p) noexcept { return uint16_t((p[0] << 8) | p[1]); }
inline uint16_t le_u16(const uint8_t *p) noexcept { return uint16_t(p[0] | (p[1] << 8)); }
inline int32_t le_i32(const uint8_t *p) noexcept {
    uint32_t v = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    int32_t s;
    std::memcpy(&s, &v, 4);
    return s;
}
inline uint32_t le_u32(const uint8_t *p) noexcept {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline bool starts_with(kimix::string_view data, const char *prefix, size_t prefix_len) noexcept {
    return data.size() >= prefix_len && std::memcmp(data.data(), prefix, prefix_len) == 0;
}

inline char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : c;
}

// Case-insensitive substring search on raw bytes (mirrors Python's
// header.lower() + `in`).
bool ci_contains(kimix::string_view data, const char *needle, size_t needle_len) noexcept {
    if (data.size() < needle_len) return false;
    for (size_t i = 0; i + needle_len <= data.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle_len; ++j) {
            if (ascii_lower(data[i + j]) != ascii_lower(needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

// -------------------------------------------------------------------------
// Env resolution (image_compress.py _positive_int_from_env 131-136)
// -------------------------------------------------------------------------

#if defined(_WIN32)
// GetEnvironmentVariableA (PEB-backed) rather than std::getenv: MSVC's
// getenv only sees the CRT's environment table after _putenv, not os.environ
// mutations made by an embedding Python; the PEB is the single source of
// truth (same rationale as src/runtime/py/module.cpp's env helper).
kimix::string read_env(const char *name) noexcept {
    const DWORD len = GetEnvironmentVariableA(name, nullptr, 0);
    if (len == 0) return kimix::string();
    kimix::string value(size_t(len - 1), '\0');
    if (GetEnvironmentVariableA(name, value.data(), len) == 0) return kimix::string();
    return value;
}
#else
kimix::string read_env(const char *name) noexcept {
    const char *v = std::getenv(name);
    return v ? kimix::string(v) : kimix::string();
}
#endif

kimix::string_view trimmed(kimix::string_view s) noexcept {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

// ^[0-9]+$ with trim, then a bounded integer parse (Python ints are
// arbitrary precision; overflow here falls back exactly like a non-numeric
// value, which is indistinguishable downstream).
kimix::optional<int64_t> positive_int_from(kimix::string_view raw) noexcept {
    raw = trimmed(raw);
    if (raw.empty()) return kimix::nullopt;
    int64_t value = 0;
    for (char c : raw) {
        if (c < '0' || c > '9') return kimix::nullopt;
        if (value > (INT64_MAX - (c - '0')) / 10) return kimix::nullopt;
        value = value * 10 + (c - '0');
    }
    if (value <= 0) return kimix::nullopt;
    return value;
}

// -------------------------------------------------------------------------
// Suffix / brand tables (tools/file/utils.py 33-174)
// -------------------------------------------------------------------------

struct suffix_entry {
    const char *suffix;
    const char *mime;
};

// _TEXT_MIME_BY_SUFFIX
constexpr suffix_entry k_text_suffixes[] = {
    {".svg", "image/svg+xml"},
};

// _IMAGE_MIME_BY_SUFFIX
constexpr suffix_entry k_image_suffixes[] = {
    {".png", "image/png"},
    {".jpg", "image/jpeg"},
    {".jpeg", "image/jpeg"},
    {".gif", "image/gif"},
    {".bmp", "image/bmp"},
    {".tif", "image/tiff"},
    {".tiff", "image/tiff"},
    {".webp", "image/webp"},
    {".ico", "image/x-icon"},
    {".heic", "image/heic"},
    {".heif", "image/heif"},
    {".avif", "image/avif"},
    {".svgz", "image/svg+xml"},
};

// _VIDEO_MIME_BY_SUFFIX
constexpr suffix_entry k_video_suffixes[] = {
    {".mp4", "video/mp4"},
    {".mkv", "video/x-matroska"},
    {".avi", "video/x-msvideo"},
    {".mov", "video/quicktime"},
    {".wmv", "video/x-ms-wmv"},
    {".webm", "video/webm"},
    {".m4v", "video/x-m4v"},
    {".flv", "video/x-flv"},
    {".3gp", "video/3gpp"},
    {".3g2", "video/3gpp2"},
};

// mimetypes.guess_type stand-in for the image/*+video/* outcomes, i.e. the
// branch detect_file_type takes when the suffix is in none of the explicit
// maps above (utils.py:237-243).
//
// Python delegates to the stdlib's mimetypes module, whose *strict* suffix
// table (types_map[True], the machine-independent default set; guess_type's
// `strict` defaults to True so common_types is never consulted) is reproduced
// verbatim below, restricted to the entries whose MIME starts with image/ or
// video/.  Two fixups from mimetypes.MimeTypes._guess_file_type run before
// the lookup (see mimetypes_resolved_suffix): the suffix_map rewrite chain and
// one case-sensitive encoding suffix strip — that is what makes
// "shot.png.gz" resolve to image/png.  Entries that duplicate the explicit
// maps above are therefore still reachable through those fixups.
//
// Deliberate gap: on Windows, CPython's mimetypes additionally merges
// HKEY_CLASSES_ROOT's Content Type values into that table at first use
// (~64 extra image/video suffixes such as .3fr/.arw/.jxl/.tts and overriding
// values for .emf/.wmf/.mpa).  Reproducing the registry would make the port
// machine-dependent, so it is not ported; see the parity report.
constexpr suffix_entry k_mimetypes_fallback[] = {
    {".3g2", "video/3gpp2"},
    {".3gp", "video/3gpp"},
    {".avi", "video/vnd.avi"},
    {".avif", "image/avif"},
    {".bmp", "image/bmp"},
    {".emf", "image/emf"},
    {".fits", "image/fits"},
    {".g3", "image/g3fax"},
    {".gif", "image/gif"},
    {".heic", "image/heic"},
    {".heif", "image/heif"},
    {".ico", "image/vnd.microsoft.icon"},
    {".ief", "image/ief"},
    {".jp2", "image/jp2"},
    {".jpe", "image/jpeg"},
    {".jpeg", "image/jpeg"},
    {".jpg", "image/jpeg"},
    {".jpm", "image/jpm"},
    {".jpx", "image/jpx"},
    {".jxl", "image/jxl"},
    {".m1v", "video/mpeg"},
    {".m4v", "video/x-m4v"},
    {".mk3d", "video/matroska-3d"},
    {".mkv", "video/x-matroska"},
    {".mov", "video/quicktime"},
    {".movie", "video/x-sgi-movie"},
    {".mp4", "video/mp4"},
    {".mpa", "video/mpeg"},
    {".mpe", "video/mpeg"},
    {".mpeg", "video/mpeg"},
    {".mpg", "video/mpeg"},
    {".ogv", "video/ogg"},
    {".pbm", "image/x-portable-bitmap"},
    {".pgm", "image/x-portable-graymap"},
    {".png", "image/png"},
    {".pnm", "image/x-portable-anymap"},
    {".ppm", "image/x-portable-pixmap"},
    {".qt", "video/quicktime"},
    {".ras", "image/x-cmu-raster"},
    {".rgb", "image/x-rgb"},
    {".svg", "image/svg+xml"},
    {".t38", "image/t38"},
    {".tfx", "image/tiff-fx"},
    {".tif", "image/tiff"},
    {".tiff", "image/tiff"},
    {".webm", "video/webm"},
    {".webp", "image/webp"},
    {".wmf", "image/wmf"},
    {".wmv", "video/x-ms-wmv"},
    {".xbm", "image/x-xbitmap"},
    {".xpm", "image/x-xpixmap"},
    {".xwd", "image/x-xwindowdump"},
};

// mimetypes.suffix_map (lowercase key -> replacement suffix). The lookup is
// case-insensitive in Python (the key is lowercased before the `in` test) and
// the value is substituted verbatim.
constexpr suffix_entry k_mimetypes_suffix_map[] = {
    {".svgz", ".svg.gz"},
    {".tgz", ".tar.gz"},
    {".taz", ".tar.gz"},
    {".tz", ".tar.gz"},
    {".tbz2", ".tar.bz2"},
    {".txz", ".tar.xz"},
};

// mimetypes.encodings_map keys. Python tests `ext in self.encodings_map` on
// the *original-case* suffix, so ".Z" (compress) is distinct from ".z".
constexpr const char *k_mimetypes_encodings[] = {".gz", ".Z", ".bz2", ".xz", ".br"};

bool suffix_is(kimix::string_view suffix, const char *literal) noexcept {
    const size_t n = std::strlen(literal);
    return suffix.size() == n && std::memcmp(suffix.data(), literal, n) == 0;
}

// _NON_TEXT_SUFFIXES
constexpr const char *k_non_text_suffixes[] = {
    ".icns", ".psd", ".ai", ".eps",
    ".pdf", ".doc", ".docx", ".dot", ".dotx", ".rtf", ".odt",
    ".xls", ".xlsx", ".xlsm", ".xlt", ".xltx", ".xltm", ".ods",
    ".ppt", ".pptx", ".pptm", ".pps", ".ppsx", ".odp",
    ".pages", ".numbers", ".key",
    ".zip", ".rar", ".7z", ".tar", ".gz", ".tgz", ".bz2", ".xz", ".zst",
    ".lz", ".lz4", ".br", ".cab", ".ar", ".deb", ".rpm",
    ".mp3", ".wav", ".flac", ".ogg", ".oga", ".opus", ".aac", ".m4a", ".wma",
    ".ttf", ".otf", ".woff", ".woff2",
    ".exe", ".dll", ".so", ".dylib", ".bin", ".apk", ".ipa", ".jar",
    ".class", ".pyc", ".pyo", ".wasm",
    ".dmg", ".iso", ".img", ".sqlite", ".sqlite3", ".db", ".db3",
};

constexpr const char *k_asf_header =
    "\x30\x26\xb2\x75\x8e\x66\xcf\x11\xa6\xd9\x00\xaa\x00\x62\xce\x6c";

// PurePath(str(path)).suffix.lower(): last '.' in the file name (the part
// after the last separator); empty when the name starts with '.' or has no
// '.'.
kimix::string_view path_suffix_lower(kimix::string_view path) noexcept {
    size_t name_begin = 0;
    for (size_t i = path.size(); i-- > 0;) {
        if (path[i] == '/' || path[i] == '\\') {
            name_begin = i + 1;
            break;
        }
    }
    size_t dot = kimix::string_view::npos;
    for (size_t i = path.size(); i-- > name_begin;) {
        if (path[i] == '.') {
            dot = i;
            break;
        }
    }
    if (dot == kimix::string_view::npos || dot == name_begin) return kimix::string_view();
    kimix::string_view suffix = path.substr(dot);
    return suffix; // caller compares against lowercase keys via icmp
}

bool suffix_icmp(kimix::string_view suffix, const char *lower_key) noexcept {
    const size_t n = std::strlen(lower_key);
    if (suffix.size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (ascii_lower(suffix[i]) != lower_key[i]) return false;
    }
    return true;
}

template <size_t N>
const char *lookup_suffix(kimix::string_view suffix, const suffix_entry (&table)[N]) noexcept {
    for (const auto &entry : table) {
        if (suffix_icmp(suffix, entry.suffix)) return entry.mime;
    }
    return nullptr;
}

template <size_t N>
bool in_non_text(kimix::string_view suffix, const char *const (&table)[N]) noexcept {
    for (const char *entry : table) {
        if (suffix_icmp(suffix, entry)) return true;
    }
    return false;
}

// mimetypes.MimeTypes._guess_file_type's suffix resolution, expressed over the
// final path component:
//     base, ext = splitext(path)
//     while ext.lower() in suffix_map: base, ext = splitext(base + suffix_map[...])
//     if ext in encodings_map: base, ext = splitext(base)   # case sensitive
// Returns a view of the resolved (not lowercased; callers compare with
// suffix_icmp) extension. `scratch` is only touched when a fixup rewrites the
// suffix, so the common no-fixup path stays allocation free.
kimix::string_view mimetypes_resolved_suffix(kimix::string_view path, kimix::string &scratch) noexcept {
    kimix::string_view work = path;
    kimix::string_view ext = path_suffix_lower(work);
    if (const char *mapped = lookup_suffix(ext, k_mimetypes_suffix_map)) {
        const kimix::string_view base = work.substr(0, work.size() - ext.size());
        scratch.assign(base.data(), base.size());
        scratch += mapped;
        work = scratch;
        ext = path_suffix_lower(work);
        for (int guard = 0; guard < 8; ++guard) {
            const char *again = lookup_suffix(ext, k_mimetypes_suffix_map);
            if (again == nullptr) break;
            kimix::string next(work.substr(0, work.size() - ext.size()));
            next += again;
            scratch = std::move(next);
            work = scratch;
            ext = path_suffix_lower(work);
        }
    }
    if (ext.empty()) return ext;
    for (const char *encoding : k_mimetypes_encodings) {
        if (suffix_is(ext, encoding)) {
            kimix::string base(work.substr(0, work.size() - ext.size()));
            scratch = std::move(base);
            ext = path_suffix_lower(scratch);
            break;
        }
    }
    return ext;
}

// The mime_type half of mimetypes.guess_type (strict=True) for the
// image/*+video/* subset, or nullptr.
const char *lookup_mimetypes_fallback(kimix::string_view path, kimix::string &scratch) noexcept {
    return lookup_suffix(mimetypes_resolved_suffix(path, scratch), k_mimetypes_fallback);
}

// _sniff_ftyp_brand: ISO-BMFF major brand at offset 8..12, lowercased and
// whitespace-stripped.
kimix::string sniff_ftyp_brand(kimix::string_view header) noexcept {
    if (header.size() < 12 || std::memcmp(header.data() + 4, "ftyp", 4) != 0) {
        return kimix::string();
    }
    kimix::string brand;
    brand.reserve(4);
    for (size_t i = 8; i < 12; ++i) {
        const uint8_t raw = static_cast<uint8_t>(header[i]);
        // header[8:12].decode("ascii", errors="ignore") drops every non-ASCII
        // byte outright, so bytes >= 0x80 contribute nothing.
        if (raw >= 0x80) continue;
        const char c = ascii_lower(static_cast<char>(raw));
        // ...lower().strip(): str.strip() removes every ASCII whitespace
        // character, which is not just ' '/\t/\r/\n -- it also covers \v,
        // \f and the \x1c-\x1f separators ('\x1c'.isspace() is True).
        if (c == ' ' || (c >= '\x09' && c <= '\x0d') || (c >= '\x1c' && c <= '\x1f')) continue;
        brand.push_back(c);
    }
    return brand;
}

// -------------------------------------------------------------------------
// Format policy tables (image_format_policy.py 56-63)
// -------------------------------------------------------------------------

struct linux_decoder {
    const char *command;
    const char *package_name;
};

// Normalized MIME -> dedicated Linux decoder (nullptr == none named).
const linux_decoder *unsupported_format_decoder(kimix::string_view normalized_mime) noexcept {
    static const linux_decoder k_heif{"heif-convert", "libheif-examples"};
    if (normalized_mime == "image/avif") return nullptr;
    if (normalized_mime == "image/heic") return &k_heif;
    if (normalized_mime == "image/heif") return &k_heif;
    if (normalized_mime == "image/bmp") return nullptr;
    if (normalized_mime == "image/tiff") return nullptr;
    if (normalized_mime == "image/x-icon") return nullptr;
    return nullptr; // entry absent: still refused, just no tailored hint
}

// _TRAILING_EXTENSION_RE.sub("", path): strip ".<name-chars>" where
// name-chars exclude '.', '/' and '\'.
kimix::string strip_trailing_extension(kimix::string_view path) noexcept {
    for (size_t i = path.size(); i-- > 0;) {
        const char c = path[i];
        if (c == '/' || c == '\\') break;
        if (c == '.') return kimix::string(path.substr(0, i));
    }
    return kimix::string(path);
}

// -------------------------------------------------------------------------
// Local base64 encoder (payload_builder, plan §3.6 — padded standard
// alphabet, no line breaks; byte-identical to pybase64.b64encode)
// -------------------------------------------------------------------------

constexpr char k_base64_alpha[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void base64_encode(kimix::span<const uint8_t> in, kimix::string &out) noexcept {
    const size_t n = in.size();
    out.reserve(out.size() + ((n + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= n) {
        const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8) | uint32_t(in[i + 2]);
        out.push_back(k_base64_alpha[(v >> 18) & 63]);
        out.push_back(k_base64_alpha[(v >> 12) & 63]);
        out.push_back(k_base64_alpha[(v >> 6) & 63]);
        out.push_back(k_base64_alpha[v & 63]);
        i += 3;
    }
    const size_t rem = n - i;
    if (rem == 1) {
        const uint32_t v = uint32_t(in[i]) << 16;
        out.push_back(k_base64_alpha[(v >> 18) & 63]);
        out.push_back(k_base64_alpha[(v >> 12) & 63]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8);
        out.push_back(k_base64_alpha[(v >> 18) & 63]);
        out.push_back(k_base64_alpha[(v >> 12) & 63]);
        out.push_back(k_base64_alpha[(v >> 6) & 63]);
        out.push_back('=');
    }
}

bool base64_decode(kimix::string_view in, kimix::vector<uint8_t> &out) noexcept {
    static const int8_t table[256] = {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 62, -1, -1, -1, 63,
        52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, -1, -1, -1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
        15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, -1,
        -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
        41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    out.clear();
    if (in.empty()) return true;
    if (in.size() % 4 != 0) return false;

    size_t padding = 0;
    if (in[in.size() - 1] == '=') {
        ++padding;
        if (in.size() >= 2 && in[in.size() - 2] == '=') ++padding;
    }
    out.reserve((in.size() * 3) / 4 - padding);

    uint32_t buf = 0;
    int bits = 0;
    for (char ch : in) {
        if (ch == '=') break;
        const int8_t v = table[static_cast<uint8_t>(ch)];
        if (v < 0) return false;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            out.push_back(static_cast<uint8_t>((buf >> (bits - 8)) & 0xFF));
            bits -= 8;
        }
    }
    return true;
}

// HTML escape with quote=True: & < > " ' -> &amp; &lt; &gt; &quot; &#x27;
// (Python html.escape).
kimix::string html_escape_quoted(kimix::string_view value) noexcept {
    kimix::string out;
    out.reserve(value.size());
    for (char c : value) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#x27;";
            break;
        default:
            out.push_back(c);
            break;
        }
    }
    return out;
}

}
using namespace src_builtin_tools_read_image_tool; // anonymous namespace

// ---------------------------------------------------------------------------
// image_sniff
// ---------------------------------------------------------------------------

kimix::optional<int32_t> read_exif_orientation(kimix::string_view data, size_t start, size_t end) noexcept {
    const size_t bounded_end = std::min(end, data.size());
    const uint8_t *const d = reinterpret_cast<const uint8_t *>(data.data());

    // 'Exif\0\0' preamble, then the TIFF header.
    if (start + 6 > bounded_end || std::memcmp(d + start, "Exif\x00\x00", 6) != 0) {
        return kimix::nullopt;
    }
    const size_t tiff = start + 6;
    if (tiff + 8 > bounded_end) return kimix::nullopt;

    const bool little_endian = data[tiff] == 'I' && data[tiff + 1] == 'I';
    const bool big_endian = data[tiff] == 'M' && data[tiff + 1] == 'M';
    if (!little_endian && !big_endian) return kimix::nullopt;

    const auto u16 = [&](size_t offset) -> uint16_t {
        return little_endian ? le_u16(d + offset) : be_u16(d + offset);
    };
    const auto u32 = [&](size_t offset) -> uint32_t {
        return little_endian ? le_u32(d + offset)
                             : (uint32_t(d[offset]) << 24) | (uint32_t(d[offset + 1]) << 16) |
                                   (uint32_t(d[offset + 2]) << 8) | uint32_t(d[offset + 3]);
    };

    if (u16(tiff + 2) != 42) return kimix::nullopt;
    const size_t ifd = tiff + u32(tiff + 4);
    if (ifd + 2 > bounded_end) return kimix::nullopt;
    const uint16_t entry_count = u16(ifd);
    for (uint16_t i = 0; i < entry_count; ++i) {
        const size_t entry = ifd + 2 + size_t(i) * 12;
        if (entry + 12 > bounded_end) return kimix::nullopt;
        if (u16(entry) == 0x0112) {
            // Type SHORT: the value sits in the first two bytes of the
            // 4-byte value field, in the TIFF byte order.
            const uint16_t value = u16(entry + 8);
            if (value >= 1 && value <= 8) return int32_t(value);
            return kimix::nullopt;
        }
    }
    return kimix::nullopt;
}

kimix::optional<image_dimensions> sniff_image_dimensions(kimix::string_view data) noexcept {
    const uint8_t *const d = reinterpret_cast<const uint8_t *>(data.data());
    const size_t n = data.size();

    // PNG — IHDR is the first chunk; width/height are big-endian uint32 at
    // offsets 16 and 20.
    if (starts_with(data, "\x89PNG\r\n\x1a\n", 8) && n >= 24) {
        const auto be_u32 = [d](size_t off) -> int64_t {
            return int64_t((uint32_t(d[off]) << 24) | (uint32_t(d[off + 1]) << 16) |
                           (uint32_t(d[off + 2]) << 8) | uint32_t(d[off + 3]));
        };
        return image_dimensions{be_u32(16), be_u32(20), false};
    }

    // GIF — logical-screen width/height are little-endian uint16 at 6 and 8.
    if ((starts_with(data, "GIF87a", 6) || starts_with(data, "GIF89a", 6)) && n >= 10) {
        return image_dimensions{int64_t(le_u16(d + 6)), int64_t(le_u16(d + 8)), false};
    }

    // BMP — DIB header width/height are little-endian int32 at 18 and 22
    // (height may be negative for top-down bitmaps; abs() is taken in
    // arbitrary precision, so abs(int32 min) is 2147483648, not INT32_MAX).
    if (starts_with(data, "BM", 2) && n >= 26) {
        const int64_t raw_height = le_i32(d + 22);
        return image_dimensions{int64_t(le_i32(d + 18)), raw_height < 0 ? -raw_height : raw_height, false};
    }

    // WebP — RIFF container; VP8/VP8L/VP8X each store dimensions
    // differently in the chunk that follows the 'WEBP' tag.
    if (starts_with(data, "RIFF", 4) && n >= 30) {
        if (std::memcmp(d + 12, "VP8 ", 4) == 0) {
            return image_dimensions{int32_t(le_u16(d + 26) & 0x3FFF),
                                    int32_t(le_u16(d + 28) & 0x3FFF), false};
        }
        if (std::memcmp(d + 12, "VP8L", 4) == 0 && n >= 25) {
            const uint32_t bits = le_u32(d + 21);
            return image_dimensions{int32_t((bits & 0x3FFF) + 1),
                                    int32_t(((bits >> 14) & 0x3FFF) + 1), false};
        }
        if (std::memcmp(d + 12, "VP8X", 4) == 0) {
            const int32_t width = 1 + int32_t(d[24] | (d[25] << 8) | (d[26] << 16));
            const int32_t height = 1 + int32_t(d[27] | (d[28] << 8) | (d[29] << 16));
            return image_dimensions{width, height, false};
        }
    }

    // JPEG — scan segment markers for a Start-Of-Frame (SOFn) marker, whose
    // payload carries height/width as big-endian uint16. An EXIF APP1
    // segment encountered on the way supplies the orientation.
    if (starts_with(data, "\xff\xd8", 2)) {
        kimix::optional<int32_t> orientation;
        size_t offset = 2;
        while (offset + 9 < n) {
            if (d[offset] != 0xFF) {
                offset += 1;
                continue;
            }
            const uint8_t marker = d[offset + 1];
            // SOFn markers carry frame dimensions; skip SOF4/SOF8/SOF12
            // (0xC4/0xC8/0xCC).
        if (marker >= 0xC0 && marker <= 0xCF &&
            marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                const int32_t height = int32_t(be_u16(d + offset + 5));
                const int32_t width = int32_t(be_u16(d + offset + 7));
                if (orientation.has_value() && *orientation >= 5) {
                    return image_dimensions{height, width, true};
                }
                return image_dimensions{width, height, false};
            }
            // Standalone markers (RSTn, SOI, EOI) carry no length field.
            if (marker == 0xD8 || marker == 0xD9 || (marker >= 0xD0 && marker <= 0xD7)) {
                offset += 2;
                continue;
            }
            const uint16_t segment_length = be_u16(d + offset + 2);
            if (segment_length < 2) break;
            if (marker == 0xE1 && !orientation.has_value()) {
                orientation = read_exif_orientation(data, offset + 4, offset + 2 + segment_length);
            }
            offset += 2 + segment_length;
        }
    }

    return kimix::nullopt;
}

bool is_animated_webp(kimix::string_view data) noexcept {
    return data.size() >= 21 &&
           std::memcmp(data.data(), "RIFF", 4) == 0 &&
           std::memcmp(data.data() + 8, "WEBP", 4) == 0 &&
           std::memcmp(data.data() + 12, "VP8X", 4) == 0 &&
           (uint8_t(data[20]) & 0x02) != 0;
}

// ---------------------------------------------------------------------------
// file_type
// ---------------------------------------------------------------------------

kimix::optional<file_type> sniff_media_from_magic(kimix::string_view data) noexcept {
    if (data.size() > k_media_sniff_bytes) data = data.substr(0, k_media_sniff_bytes);
    const uint8_t *const d = reinterpret_cast<const uint8_t *>(data.data());

    if (starts_with(data, "\x89PNG\r\n\x1a\n", 8)) return file_type{media_kind::image, "image/png"};
    if (starts_with(data, "\xff\xd8\xff", 3)) return file_type{media_kind::image, "image/jpeg"};
    if (starts_with(data, "GIF87a", 6) || starts_with(data, "GIF89a", 6)) return file_type{media_kind::image, "image/gif"};
    if (starts_with(data, "BM", 2)) return file_type{media_kind::image, "image/bmp"};
    if (starts_with(data, "II*\x00", 4) || starts_with(data, "MM\x00*", 4)) return file_type{media_kind::image, "image/tiff"};
    if (starts_with(data, "\x00\x00\x01\x00", 4)) return file_type{media_kind::image, "image/x-icon"};
    if (starts_with(data, "RIFF", 4) && data.size() >= 12) {
        if (std::memcmp(d + 8, "WEBP", 4) == 0) return file_type{media_kind::image, "image/webp"};
        if (std::memcmp(d + 8, "AVI ", 4) == 0) return file_type{media_kind::video, "video/x-msvideo"};
    }
    if (starts_with(data, "FLV", 3)) return file_type{media_kind::video, "video/x-flv"};
    if (data.size() >= 16 && std::memcmp(d, k_asf_header, 16) == 0) {
        return file_type{media_kind::video, "video/x-ms-wmv"};
    }
    if (starts_with(data, "\x1a\x45\xdf\xa3", 4)) {
        if (ci_contains(data, "webm", 4)) return file_type{media_kind::video, "video/webm"};
        if (ci_contains(data, "matroska", 8)) return file_type{media_kind::video, "video/x-matroska"};
    }
    const kimix::string brand = sniff_ftyp_brand(data);
    if (!brand.empty()) {
        // _FTYP_IMAGE_BRANDS
        if (brand == "avif" || brand == "avis") return file_type{media_kind::image, "image/avif"};
        if (brand == "heic" || brand == "hevc") return file_type{media_kind::image, "image/heic"};
        if (brand == "heif" || brand == "heix" || brand == "mif1" || brand == "msf1") {
            return file_type{media_kind::image, "image/heif"};
        }
        // _FTYP_VIDEO_BRANDS
        if (brand == "isom" || brand == "iso2" || brand == "iso5" || brand == "mp41" ||
            brand == "mp42" || brand == "avc1" || brand == "mp4v") {
            return file_type{media_kind::video, "video/mp4"};
        }
        if (brand == "m4v") return file_type{media_kind::video, "video/x-m4v"};
        if (brand == "qt") return file_type{media_kind::video, "video/quicktime"};
        if (brand == "3gp4" || brand == "3gp5" || brand == "3gp6" || brand == "3gp7") {
            return file_type{media_kind::video, "video/3gpp"};
        }
        if (brand == "3g2") return file_type{media_kind::video, "video/3gpp2"};
    }
    return kimix::nullopt;
}

file_type detect_file_type(kimix::string_view path, kimix::string_view header, bool has_header) noexcept {
    const kimix::string_view suffix = path_suffix_lower(path);

    kimix::string scratch; // only allocated when a mimetypes fixup rewrites the suffix
    kimix::optional<file_type> media_hint;
    if (const char *mime = lookup_suffix(suffix, k_text_suffixes)) {
        media_hint = file_type{media_kind::text, mime};
    } else if (const char *mime2 = lookup_suffix(suffix, k_image_suffixes)) {
        media_hint = file_type{media_kind::image, mime2};
    } else if (const char *mime3 = lookup_suffix(suffix, k_video_suffixes)) {
        media_hint = file_type{media_kind::video, mime3};
    } else if (const char *mime4 = lookup_mimetypes_fallback(path, scratch)) {
        // mimetypes.guess_type stand-in (only image/* and video/* outcomes
        // matter here). It runs on the *path* — not on `suffix` — because
        // guess_type re-derives the extension after its suffix_map/encoding
        // fixups.
        const bool is_video = std::strncmp(mime4, "video/", 6) == 0;
        media_hint = file_type{is_video ? media_kind::video : media_kind::image, mime4};
    }

    if (media_hint && (media_hint->kind == media_kind::image || media_hint->kind == media_kind::video)) {
        return *media_hint;
    }

    if (has_header) {
        if (const auto sniffed = sniff_media_from_magic(header)) {
            if (media_hint && sniffed->kind != media_hint->kind) {
                return file_type{media_kind::unknown, kimix::string()};
            }
            return *sniffed;
        }
        // NUL bytes indicate binary content.
        if (header.find(char(0)) != kimix::string_view::npos) {
            return file_type{media_kind::unknown, kimix::string()};
        }
    }

    if (media_hint) return *media_hint;
    if (in_non_text(suffix, k_non_text_suffixes)) {
        return file_type{media_kind::unknown, kimix::string()};
    }
    return file_type{media_kind::text, "text/plain"};
}

// ---------------------------------------------------------------------------
// image_policy
// ---------------------------------------------------------------------------

kimix::string normalize_image_mime(kimix::string_view mime) noexcept {
    const size_t semi = mime.find(';');
    kimix::string base = kimix::string(trimmed(mime.substr(0, semi)));
    for (char &c : base) c = ascii_lower(c);
    if (base == "image/jpg") return kimix::string("image/jpeg");
    return base;
}

bool is_model_accepted_image_mime(kimix::string_view mime) noexcept {
    const kimix::string normalized = normalize_image_mime(mime);
    return normalized == "image/png" || normalized == "image/jpeg" ||
           normalized == "image/gif" || normalized == "image/webp";
}

kimix::string build_image_conversion_guidance(kimix::string_view path, kimix::string_view mime, kimix::string_view os_kind) noexcept {
    const kimix::string converted = strip_trailing_extension(path) + ".jpg";
    const kimix::string normalized = normalize_image_mime(mime);
    const linux_decoder *decoder = unsupported_format_decoder(normalized);
    const kimix::string magick = kimix::string("magick \"") + kimix::string(path) + "\" \"" + converted + "\"";

    kimix::string guidance;
    if (os_kind == "macOS") {
        guidance = kimix::string("On macOS: sips -s format jpeg \"") + kimix::string(path) +
                   "\" --out \"" + converted + "\"";
    } else if (os_kind == "Linux") {
        if (decoder == nullptr) {
            guidance = kimix::string("On Linux, with ImageMagick: ") + magick;
        } else {
            guidance = kimix::string("On Linux: ") + decoder->command + " \"" + kimix::string(path) +
                       "\" \"" + converted + "\" (package " + decoder->package_name +
                       "), or with ImageMagick: " + magick;
        }
    } else if (os_kind == "Windows") {
        guidance = kimix::string("On Windows, with ImageMagick: ") + magick +
                   " (install it first if missing: winget install ImageMagick.ImageMagick)";
    } else {
        guidance = kimix::string("Options: sips -s format jpeg \"") + kimix::string(path) +
                   "\" --out \"" + converted + "\" (macOS)";
        if (decoder != nullptr) {
            guidance += kimix::string(", ") + decoder->command + " \"" + kimix::string(path) +
                        "\" \"" + converted + "\" (Linux, package " + decoder->package_name + ")";
        }
        guidance += kimix::string(", or ") + magick + " (ImageMagick)";
    }

    return kimix::string("\"") + kimix::string(path) + "\" is an " + kimix::string(mime) +
           " image, which the provider does not accept. " +
           "Convert it to JPEG first, then read the converted file. " + guidance;
}

int32_t resolve_max_image_edge_px_from(kimix::string_view raw, int32_t fallback) noexcept {
    const auto parsed = positive_int_from(raw);
    if (!parsed.has_value() || *parsed > int64_t(INT32_MAX)) return fallback;
    return int32_t(*parsed);
}

int64_t resolve_read_image_byte_budget_from(kimix::string_view raw, int64_t fallback) noexcept {
    const auto parsed = positive_int_from(raw);
    return parsed.value_or(fallback);
}

int32_t resolve_max_image_edge_px() noexcept {
    return resolve_max_image_edge_px_from(read_env("KIMI_IMAGE_MAX_EDGE_PX"), k_max_image_edge_px);
}

int64_t resolve_read_image_byte_budget() noexcept {
    return resolve_read_image_byte_budget_from(read_env("KIMI_IMAGE_READ_BYTE_BUDGET"), k_read_image_byte_budget);
}

kimix::string format_byte_size(int64_t n) noexcept {
    if (n < 1024) return kimix::format("{} B", n);
    if (n < 1024 * 1024) {
        // JS Math.round semantics (round half up), matching the TS original:
        // floor(n / 1024 + 0.5) == floor((2n + 1024) / 2048) for n >= 0.
        const int64_t kb = (2 * n + 1024) / 2048;
        return kimix::format("{} KB", kb);
    }
    // f"{n / (1024 * 1024):.1f} MB": Python float formatting rounds
    // half-to-even at the digit level. Compute the exact decimal digits of
    // n/2^20 (binary fractions are exact in decimal) and round half-even.
    const int64_t mb_floor = n / (1024 * 1024);
    const int64_t rem = n % (1024 * 1024);
    const int64_t tenths = (rem * 10) / (1024 * 1024);
    const int64_t leftover20 = rem * 10 - tenths * (1024 * 1024); // in units of 1/2^20
    int64_t d1 = tenths;
    if (leftover20 * 2 > 1024 * 1024 ||
        (leftover20 * 2 == 1024 * 1024 && tenths % 2 == 1)) {
        ++d1;
    }
    int64_t whole = mb_floor;
    if (d1 == 10) {
        d1 = 0;
        ++whole;
    }
    return kimix::format("{}.{} MB", whole, d1);
}

kimix::optional<crop_region> parse_region_pct(kimix::string_view spec, int32_t orig_w, int32_t orig_h, bool *is_overflow) noexcept {
    if (is_overflow) *is_overflow = false;

    kimix::string_view fields[4];
    size_t field_count = 0;
    size_t start = 0;
    bool too_many = false;
    for (size_t i = 0; i <= spec.size(); ++i) {
        if (i == spec.size() || spec[i] == ',') {
            if (field_count == 4) {
                too_many = true;
                break;
            }
            fields[field_count++] = spec.substr(start, i - start);
            start = i + 1;
        }
    }
    if (too_many || field_count != 4) return kimix::nullopt;

    double values[4];
    for (size_t i = 0; i < 4; ++i) {
        const std::string field(fields[i]); // strtod needs NUL termination
        const char *begin = field.c_str();
        char *end = nullptr;
        const double value = std::strtod(begin, &end);
        if (end != begin + field.size()) return kimix::nullopt; // non-numeric / trailing junk
        if (value != value) return kimix::nullopt;               // NaN -> ValueError path
        if (value == HUGE_VAL || value == -HUGE_VAL) {
            // int(float('inf')) raises OverflowError in Python, which is NOT
            // caught by the tool's except clause -> generic failure (plan §8).
            if (is_overflow) *is_overflow = true;
            return kimix::nullopt;
        }
        values[i] = value;
    }

    const auto to_px = [](double dim, double pct) -> int64_t {
        const double v = dim * pct / 100.0;
        return v >= 0.0 ? int64_t(v) : -int64_t(-v); // int() truncation toward zero
    };

    crop_region region;
    region.x = int32_t(to_px(orig_w, values[0]));
    region.y = int32_t(to_px(orig_h, values[1]));
    region.width = int32_t(std::max<int64_t>(1, to_px(orig_w, values[2])));
    region.height = int32_t(std::max<int64_t>(1, to_px(orig_h, values[3])));
    return region;
}

// ---------------------------------------------------------------------------
// compress_ladder
// ---------------------------------------------------------------------------

kimix::optional<std::pair<int32_t, int32_t>> fit_dimensions(int32_t w, int32_t h, int32_t edge) noexcept {
    const int32_t longest = std::max(w, h);
    if (longest <= edge) return kimix::nullopt;
    const double factor = double(edge) / double(longest);
    const auto rounded = [factor](int32_t dim) -> int32_t {
        const double v = double(dim) * factor + 0.5;
        int64_t f = int64_t(v);
        if (v < 0.0 && double(f) != v) --f; // floor for completeness
        return int32_t(std::max<int64_t>(1, f));
    };
    return std::pair<int32_t, int32_t>{rounded(w), rounded(h)};
}

kimix::vector<ladder_rung> build_ladder_plan(bool prefer_lossless, int32_t current_w, int32_t current_h, int64_t byte_budget) noexcept {
    (void)byte_budget; // the stopping rule is applied by the executor using
                       // real encoded lengths; the plan is rung order only.

    kimix::vector<ladder_rung> rungs;
    int32_t w = current_w;
    int32_t h = current_h;

    const auto push_jpeg_ladder = [&rungs](int32_t edge) {
        for (const int32_t quality : k_jpeg_quality_steps) {
            rungs.push_back(ladder_rung{ladder_rung::encode_format::jpeg, edge, quality});
        }
    };

    if (prefer_lossless) {
        // Lossless PNG first: best for screenshots/UI (sharp text) and
        // keeps alpha.
        rungs.push_back(ladder_rung{ladder_rung::encode_format::png, 0, 0});

        // Over budget: progressively smaller PNGs (down to the floor) before
        // going lossy. _fit_within_edge returns the same object when the
        // level already fits -> that rung is skipped.
        for (const int32_t edge : k_fallback_edges_px) {
            if (edge < k_png_rescale_floor_px) break;
            if (const auto fitted = fit_dimensions(w, h, edge)) {
                rungs.push_back(ladder_rung{ladder_rung::encode_format::png, edge, 0});
            }
        }

        // Lossy JPEG ladder (drops transparency) at the floored size, then at
        // each sub-floor edge until the budget is met.
        push_jpeg_ladder(0);
        for (const int32_t edge : k_fallback_edges_px) {
            if (edge >= k_png_rescale_floor_px) continue;
            if (const auto fitted = fit_dimensions(w, h, edge)) {
                push_jpeg_ladder(edge);
            }
        }
        return rungs;
    }

    // JPEG source: quality ladder at the fitted size, then the full ladder
    // again at each fallback rescale.
    push_jpeg_ladder(0);
    for (const int32_t edge : k_fallback_edges_px) {
        if (const auto fitted = fit_dimensions(w, h, edge)) {
            push_jpeg_ladder(edge);
        }
    }
    return rungs;
}

kimix::vector<std::pair<int32_t, int32_t>> mipmap_level_dims(int32_t w, int32_t h) noexcept {
    kimix::vector<std::pair<int32_t, int32_t>> levels;
    levels.push_back({w, h});
    while (w > k_min_mipmap_edge_px && h > k_min_mipmap_edge_px) {
        const int32_t w2 = w / 2;
        const int32_t h2 = h / 2;
        if (w2 < k_min_mipmap_edge_px || h2 < k_min_mipmap_edge_px) break;
        levels.push_back({w2, h2});
        w = w2;
        h = h2;
    }
    return levels;
}

kimix::optional<size_t> first_mipmap_level_for_edge(kimix::span<const std::pair<int32_t, int32_t>> levels, int32_t max_edge) noexcept {
    if (levels.empty()) return kimix::nullopt;
    for (size_t i = 0; i < levels.size(); ++i) {
        if (std::max(levels[i].first, levels[i].second) <= max_edge) return i;
    }
    return levels.size() - 1;
}

void box_downsample_2x2(const uint8_t *src, int32_t w, int32_t h, int32_t channels, uint8_t *dst) noexcept {
    if (src == nullptr || dst == nullptr || (channels != 3 && channels != 4) || w < 2 || h < 2) {
        return;
    }
    const int32_t w2 = w / 2;
    const int32_t h2 = h / 2;
    const int32_t stride = w * channels;
    for (int32_t y = 0; y < h2; ++y) {
        const uint8_t *row0 = src + int64_t(y) * 2 * stride;
        const uint8_t *row1 = row0 + stride;
        uint8_t *out = dst + int64_t(y) * w2 * channels;
        for (int32_t x = 0; x < w2; ++x) {
            const uint8_t *p00 = row0 + int64_t(x) * 2 * channels;
            const uint8_t *p01 = p00 + channels;
            const uint8_t *p10 = row1 + int64_t(x) * 2 * channels;
            const uint8_t *p11 = p10 + channels;
            uint8_t *o = out + int64_t(x) * channels;
            for (int32_t c = 0; c < channels; ++c) {
                // numpy mean(...).astype(uint8) truncates; for uint8 inputs
                // the float mean truncation equals integer (a+b+c+d)/4.
                o[c] = uint8_t((uint32_t(p00[c]) + p01[c] + p10[c] + p11[c]) / 4);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// payload_builder
// ---------------------------------------------------------------------------

kimix::string to_data_url(kimix::string_view mime, kimix::span<const uint8_t> data) noexcept {
    kimix::string out;
    out.reserve(mime.size() + 22 + ((data.size() + 2) / 3) * 4);
    out += "data:";
    out += mime;
    out += ";base64,";
    base64_encode(data, out);
    return out;
}

kimix::string build_media_note(media_kind kind, kimix::string_view mime, int64_t byte_size, kimix::optional<image_dimensions> dims, kimix::optional<delivery_info> delivery) noexcept {
    const bool is_image = kind == media_kind::image;
    kimix::vector<kimix::string> parts;

    parts.push_back(kimix::format("Read {} file.", is_image ? "image" : "video"));
    parts.push_back(kimix::format("Mime type: {}.", mime));
    parts.push_back(kimix::format("Size: {} bytes.", byte_size));

    if (is_image && dims.has_value()) {
        parts.push_back(kimix::format("Original dimensions: {}x{} pixels.", dims->width, dims->height));
    }

    if (delivery.has_value() && delivery->kind == delivery_info::delivery_kind::downsampled) {
        parts.push_back(kimix::format(
            "The attached image was downsampled to {}x{} pixels ({}, {}) to fit model limits; fine detail may be lost.",
            delivery->width, delivery->height, delivery->mime_type, format_byte_size(delivery->byte_length)));
        parts.push_back(kimix::string(
            "To inspect fine detail, call read_image again with the region parameter "
            "(original-image pixel coordinates) to view a crop at full fidelity."));
        if (delivery->mipmap) {
            parts.push_back(kimix::string(
                "Warning: Mip-map downsampling (2x2 bilinear averaging) was used "
                "because standard compression could not meet the delivery limits; "
                "fine detail may be significantly reduced."));
        }
    } else if (delivery.has_value() && delivery->kind == delivery_info::delivery_kind::crop &&
               delivery->region.has_value()) {
        const crop_region &region = *delivery->region;
        const kimix::string how = delivery->resized
                                      ? kimix::format(", downsampled to {}x{} pixels", delivery->width, delivery->height)
                                      : kimix::string(" at native resolution");
        parts.push_back(kimix::format(
            "Showing region (x={}, y={}, width={}, height={}) of the original image{}.",
            region.x, region.y, region.width, region.height, how));
        parts.push_back(kimix::format(
            "To output coordinates in original-image pixels, locate them within this "
            "crop and add the region offset (x={}, y={}).",
            region.x, region.y));
    } else if (delivery.has_value() && delivery->kind == delivery_info::delivery_kind::full) {
        parts.push_back(kimix::string("Shown at native resolution; no downscaling applied."));
    }

    if (is_image && dims.has_value() &&
        (!delivery.has_value() || delivery->kind != delivery_info::delivery_kind::crop)) {
        parts.push_back(kimix::string(
            "If you need to output coordinates, output relative coordinates first "
            "and compute absolute coordinates using the original image size."));
    }

    parts.push_back(kimix::string(
        "If you generate or edit images or videos via commands or scripts, "
        "read the result back immediately before continuing."));

    kimix::string joined;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) joined.push_back(' ');
        joined += parts[i];
    }
    return kimix::string("<system>") + joined + "</system>";
}

kimix::string build_image_delivery_limit_error(int64_t final_bytes, int64_t read_byte_budget, int32_t max_edge) noexcept {
    return kimix::format(
        "Image is too large to send safely after compression ({} bytes; "
        "limit {} bytes and {}px on the longest edge). "
        "The original image was not sent to the model. Do not retry the same file unchanged. "
        "Use Bash or an available image-processing tool to create a smaller copy within both "
        "limits, then call read_image on the smaller copy.",
        final_bytes, read_byte_budget, max_edge);
}

kimix::string build_image_decode_limit_error(int64_t final_bytes) noexcept {
    return kimix::format(
        "Image is too large to process safely for region or full_resolution "
        "({} bytes; safe decode limit {} bytes). "
        "The original image was not sent to the model. Do not retry the same file unchanged. "
        "Use Bash or an available image-processing tool to create a smaller copy or crop the "
        "needed region into a separate image, then call read_image on the resulting file.",
        final_bytes, k_max_image_decode_bytes);
}

kimix::string build_full_resolution_limit_error(kimix::string_view path, int64_t final_bytes) noexcept {
    return kimix::format(
        "\"{}\" is {} bytes ({}), over the {}-byte ({}) per-image limit, "
        "so full_resolution cannot be honored. "
        "Use region to view a crop at full fidelity instead.",
        path, final_bytes, format_byte_size(final_bytes),
        k_image_byte_budget, format_byte_size(k_image_byte_budget));
}

kimix::string format_media_tag(kimix::string_view tag, kimix::span<const std::pair<kimix::string, kimix::string>> attrs) noexcept {
    if (attrs.empty()) return kimix::format("<{}>", tag);

    kimix::vector<std::pair<kimix::string, kimix::string>> sorted(attrs.begin(), attrs.end());
    kimix::sort(sorted.begin(), sorted.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });

    kimix::vector<kimix::string> rendered;
    for (const auto &attr : sorted) {
        if (attr.second.empty()) continue; // skip falsy values
        rendered.push_back(attr.first + "=\"" + html_escape_quoted(attr.second) + "\"");
    }
    if (rendered.empty()) return kimix::format("<{}>", tag);

    kimix::string out = kimix::format("<{} ", tag);
    for (size_t i = 0; i < rendered.size(); ++i) {
        if (i != 0) out.push_back(' ');
        out += rendered[i];
    }
    out.push_back('>');
    return out;
}

kimix::string build_preview_line(kimix::string_view kind, int64_t width, int64_t height, int64_t byte_length) noexcept {
    return kimix::format("[Image: {}, {}x{}, {} bytes]\n", kind, width, height, byte_length);
}

kimix::string build_pdf_preview_line(kimix::string_view kind, int64_t width, int64_t height, int64_t byte_length) noexcept {
    return kimix::format("[PDF page image: {}, {}x{}, {} bytes]\n", kind, width, height, byte_length);
}

// ---------------------------------------------------------------------------
// Tool class wrapper
// ---------------------------------------------------------------------------

namespace src_builtin_tools_read_image_tool {

const char *tool_status_name(tool_status status) noexcept {
    switch (status) {
    case tool_status::ok: return "ok";
    case tool_status::invalid_input: return "invalid_input";
    case tool_status::not_found: return "not_found";
    case tool_status::no_change: return "no_change";
    case tool_status::ambiguous: return "ambiguous";
    case tool_status::blocked: return "blocked";
    case tool_status::too_large: return "too_large";
    case tool_status::unsupported: return "unsupported";
    case tool_status::external_library: return "external_library";
    }
    return "unknown";
}

const char *media_kind_name(media_kind kind) noexcept {
    switch (kind) {
    case media_kind::text: return "text";
    case media_kind::image: return "image";
    case media_kind::video: return "video";
    case media_kind::unknown: return "unknown";
    }
    return "unknown";
}

kimix::optional<int64_t> read_int_param(const ToolParams &params, kimix::string_view key) noexcept {
    const ValueElement *el = params.get(key);
    if (el == nullptr) return kimix::nullopt;
    if (el->is_int()) return el->as_int();
    if (el->is_uint()) return static_cast<int64_t>(el->as_uint());
    return kimix::nullopt;
}

bool read_bool_param(const ToolParams &params, kimix::string_view key, bool fallback) noexcept {
    const ValueElement *el = params.get(key);
    if (el != nullptr && el->is_bool()) return el->as_bool();
    return fallback;
}

} // namespace src_builtin_tools_read_image_tool
using namespace src_builtin_tools_read_image_tool;

ReadImage::ReadImage(Session *session) : Tool(session) {}

bool ReadImage::valid() const {
    return tool_valid("read_image", session_work_dir_usable(session()));
}

static const kimix::builtin_tools::param_alias k_read_image_aliases[] = {
    {"path", "file_path file filename filepath image image_path"},
    {"header_b64", "header_base64 header_bytes file_header"},
    {"data_b64", "data_base64 file_data data bytes"},
    {"mime_type", "mime content_type media_type"},
    {"region_pct", "region region_percent crop_pct crop"},
    {"info_only", "metadata_only info summary_only"},
    {"full_resolution", "full_size native_resolution original_size"},
    {"max_megabytes", "max_mb max_size_mb megabyte_limit"},
    {"max_edge_px", "max_edge max_pixels max_dimension"},
    {"byte_budget", "budget bytes_budget max_bytes"},
    {"file_size", "size size_bytes"},
};

void ReadImage::operator()(ToolParams const *parameters,
                           kimix::string &display_str) {
    const kimix::builtin_tools::tool_display_scope k_display{
        *this, display_str};
    const kimix::builtin_tools::tool_output_spill_scope k_spill{*this, _last_result};
    // Fuzzy alias matching (tool.h): wrong-but-reasonable argument names
    // ("command" for "cmd") are accepted; the canonical name always wins.
    const kimix::builtin_tools::ToolParams k_resolved =
        kimix::builtin_tools::ToolParams::with_aliases(parameters, k_read_image_aliases);
    if (parameters != nullptr) {
        parameters = &k_resolved;
    }
    _last_result.clear();
    ToolParams result;

    auto set_error = [&result](tool_status status, kimix::string_view message) {
        // bug_tool.md item 1: failures must be model-readable. The soul
        // envelope (soul_tool_result_envelope) renders only the payload's
        // "message" / "output" keys, so an error that filled just "error"
        // reached the model as "ERROR:" (missing file) or "Tool output is
        // empty." (wrong-type file). Mirror the reason into message+output.
        result.values["ok"] = ValueElement::make_bool(false);
        result.values["status"] = ValueElement::make_string(kimix::string(tool_status_name(status)));
        result.values["message"] = ValueElement::make_string(kimix::string(message));
        result.values["output"] = ValueElement::make_string(kimix::string(message));
        result.values["error"] = ValueElement::make_string(kimix::string(message));
    };
    // Attach path/size metadata to the payload (bug_tool.md item 1: no
    // metadata was returned on failure, so an agent could not tell a missing
    // file from a corrupt one from a too-large one).
    auto attach_meta = [&result](kimix::string_view meta_path,
                                 int64_t meta_size) {
        result.values["path"] =
            ValueElement::make_string(kimix::string(meta_path));
        result.values["size"] = ValueElement::make_int(meta_size);
    };

    if (parameters == nullptr) {
        set_error(tool_status::invalid_input, "missing parameters");
        result.serialize(_last_result);
        return;
    }

    const ValueElement *path_el = parameters->get("path");
    if (path_el == nullptr || !path_el->is_string()) {
        set_error(tool_status::invalid_input, "missing or invalid path parameter");
        result.serialize(_last_result);
        return;
    }
    const kimix::string_view path = path_el->as_string();

    // Decode the optional header (base64) so detect_file_type can sniff magic.
    kimix::vector<uint8_t> header_bytes;
    const ValueElement *header_b64_el = parameters->get("header_b64");
    if (header_b64_el != nullptr && header_b64_el->is_string()) {
        if (!base64_decode(header_b64_el->as_string(), header_bytes)) {
            set_error(tool_status::invalid_input, "invalid header_b64");
            attach_meta(path, 0);
            result.serialize(_last_result);
            return;
        }
    }

    kimix::string_view header_view;
    if (!header_bytes.empty()) {
        header_view = kimix::string_view(reinterpret_cast<const char *>(header_bytes.data()), header_bytes.size());
    }

    // Optional scalar parameters with their defaults.
    const bool info_only = read_bool_param(*parameters, "info_only", false);
    const bool full_resolution = read_bool_param(*parameters, "full_resolution", false);

    int32_t max_megabytes = k_max_media_megabytes;
    if (const auto v = read_int_param(*parameters, "max_megabytes")) {
        if (*v > 0 && *v <= INT32_MAX) max_megabytes = static_cast<int32_t>(*v);
    }

    int32_t max_edge_px = resolve_max_image_edge_px();
    if (const auto v = read_int_param(*parameters, "max_edge_px")) {
        if (*v > 0 && *v <= INT32_MAX) max_edge_px = static_cast<int32_t>(*v);
    }

    int64_t byte_budget = resolve_read_image_byte_budget();
    if (const auto v = read_int_param(*parameters, "byte_budget")) {
        if (*v > 0) byte_budget = *v;
    }

    int64_t file_size = 0;
    if (const auto v = read_int_param(*parameters, "file_size")) {
        if (*v > 0) file_size = *v;
    }

    kimix::vector<uint8_t> data_bytes;
    const ValueElement *data_b64_el = parameters->get("data_b64");
    if (data_b64_el != nullptr && data_b64_el->is_string()) {
        if (!base64_decode(data_b64_el->as_string(), data_bytes)) {
            set_error(tool_status::invalid_input, "invalid data_b64");
            attach_meta(path, 0);
            result.serialize(_last_result);
            return;
        }
        if (file_size <= 0) file_size = static_cast<int64_t>(data_bytes.size());
    }

    // Failure exit with metadata (bug_tool.md item 1): every error payload
    // carries path + size so the agent can distinguish "missing" from
    // "wrong type" from "too large" without guessing.
    auto fail = [&set_error, &attach_meta, &path, &file_size, &result,
                 this](tool_status status, const kimix::string &message) {
        set_error(status, message);
        attach_meta(path, file_size);
        result.serialize(_last_result);
    };

    // Native file mode (bug_tool.md item 6): the registered contract is
    // `file_path` -> metadata + a model-readable re-encode, but the class only
    // implemented the kernel path fed with header_b64/data_b64, so a plain
    // file_path call reported ok with NO data_url, NO message and NO output -
    // the model saw "Tool output is empty.". Under a native_io session read
    // the file here and feed the real bytes through the same pipeline.
    if (data_bytes.empty() && header_bytes.empty() && _session != nullptr &&
        _session->native_io) {
        // No narrow path constructor: it converts through the ANSI code page
        // and THROWS std::system_error on bytes it cannot represent (fatal
        // with C++ exceptions disabled). The tool argument is UTF-8, work_dir
        // follows the CLI's ANSI/lossy convention; a conversion failure means
        // "file does not exist".
        kimix::filesystem::path fs_path;
        if (!kimix::path_from_utf8(path, fs_path)) {
            kimix::path_from_narrow(path, fs_path);
        }
        if (fs_path.is_relative() && !_session->work_dir.empty()) {
            kimix::filesystem::path wd;
            if (kimix::path_from_narrow(_session->work_dir, wd) ||
                kimix::path_from_utf8(_session->work_dir, wd)) {
                fs_path = wd / fs_path;
            }
        }
        // Canonical-key lock held across the existence/size checks and the
        // read; released at the end of this block before decoding.
        kimix::runtime::fs::keyed_lock_guard native_lock;
        if (!fs_path.empty()) {
            if (!native_lock.acquire(kimix::runtime::fs::canonical_key_path(fs_path)) &&
                native_lock.reentrant_error()) {
                fail(tool_status::not_found,
                     "cannot open image file: " + kimix::string(path));
                return;
            }
        }
        std::error_code ec;
        if (fs_path.empty() || !kimix::filesystem::exists(fs_path, ec)) {
            fail(tool_status::not_found,
                 "file does not exist: " + kimix::string(path));
            return;
        }
        const uintmax_t actual_size = kimix::filesystem::file_size(fs_path, ec);
        if (!ec) {
            file_size = static_cast<int64_t>(actual_size);
        }
        // Size guard BEFORE loading: never pull an oversized file into memory.
        const int64_t max_bytes_early =
            static_cast<int64_t>(max_megabytes) * 1024 * 1024;
        if (file_size > max_bytes_early) {
            fail(tool_status::too_large,
                 build_full_resolution_limit_error(path, file_size));
            return;
        }
        kimix::runtime::fs::read_file_result rr =
            kimix::runtime::fs::read_file_bytes_path(fs_path);
        if (!rr.ok()) {
            fail(tool_status::not_found,
                 "cannot open image file: " + kimix::string(path));
            return;
        }
        constexpr size_t k_header_bytes = 65536;
        const size_t header_len =
            rr.data.size() < k_header_bytes ? rr.data.size() : k_header_bytes;
        header_bytes.resize(header_len);
        if (header_len > 0) {
            std::memcpy(header_bytes.data(), rr.data.data(), header_len);
        }
        data_bytes.resize(rr.data.size());
        if (!rr.data.empty()) {
            std::memcpy(data_bytes.data(), rr.data.data(), rr.data.size());
        }
        if (!header_bytes.empty()) {
            header_view = kimix::string_view(
                reinterpret_cast<const char *>(header_bytes.data()),
                header_bytes.size());
        }
    }

    // File-type detection: explicit MIME overrides sniffed/suffix results.
    file_type ft = detect_file_type(path, header_view, !header_bytes.empty());
    const ValueElement *mime_el = parameters->get("mime_type");
    if (mime_el != nullptr && mime_el->is_string()) {
        ft.mime_type = normalize_image_mime(mime_el->as_string());
        if (ft.kind == media_kind::unknown && !ft.mime_type.empty()) {
            if (ft.mime_type.starts_with("image/")) ft.kind = media_kind::image;
            else if (ft.mime_type.starts_with("video/")) ft.kind = media_kind::video;
            else if (ft.mime_type == "image/svg+xml" || ft.mime_type == "text/plain") ft.kind = media_kind::text;
        }
    }

    result.values["ok"] = ValueElement::make_bool(true);
    result.values["status"] = ValueElement::make_string(kimix::string("ok"));
    result.values["kind"] = ValueElement::make_string(kimix::string(media_kind_name(ft.kind)));
    result.values["mime_type"] = ValueElement::make_string(ft.mime_type);
    attach_meta(path, file_size);

    if (ft.kind != media_kind::image) {
        // bug_tool.md item 1: an existing non-image file used to serialize an
        // ok payload with NO message and NO output, which the envelope
        // rendered as the useless "Tool output is empty.". Report the
        // detected type instead as an expected validation failure (status
        // unsupported, never the generic runtime-error status).
        kimix::string why = "not a supported image file: ";
        why.append(path.data(), path.size());
        why += " (detected kind '";
        why += media_kind_name(ft.kind);
        if (!ft.mime_type.empty()) {
            why += "', mime '";
            why += ft.mime_type;
            why += '\'';
          } else {
              why += '\'';
          }
        if (ft.kind == media_kind::video) {
            why += "); use the pdf/media path or a video-capable tool";
        } else {
            why += "); read_image only accepts image files";
        }
        fail(tool_status::unsupported, why);
        return;
    }

    // Provider-accepted MIME gate.
    const bool accepted = is_model_accepted_image_mime(ft.mime_type);
    result.values["accepted"] = ValueElement::make_bool(accepted);

    if (!accepted) {
        result.values["conversion_guidance"] = ValueElement::make_string(
            build_image_conversion_guidance(path, ft.mime_type, "Linux"));
        fail(tool_status::blocked,
             "image format is not accepted by the provider; convert it first");
        return;
    }

    // Sniff pixel dimensions from the header.
    const auto dims = sniff_image_dimensions(header_view);
    const image_dimensions report_dims = dims.value_or(image_dimensions{0, 0, false});
    result.values["width"] = ValueElement::make_int(static_cast<int64_t>(report_dims.width));
    result.values["height"] = ValueElement::make_int(static_cast<int64_t>(report_dims.height));
    result.values["transposed"] = ValueElement::make_bool(report_dims.transposed);
    result.values["animated"] = ValueElement::make_bool(is_animated_webp(header_view));

    // Size guard: reject files reported larger than max_megabytes.
    const int64_t max_file_bytes = static_cast<int64_t>(max_megabytes) * 1024 * 1024;
    if (file_size > max_file_bytes) {
        fail(tool_status::too_large,
             build_full_resolution_limit_error(path, file_size));
        return;
    }

    // Full-resolution / byte-budget guard (mirror read_media.py).
    if (full_resolution && file_size > k_image_byte_budget) {
        fail(tool_status::too_large,
             build_full_resolution_limit_error(path, file_size));
        return;
    }

    if (info_only) {
        result.serialize(_last_result);
        return;
    }

    // Parse region_pct into pixel coordinates.
    kimix::optional<crop_region> region;
    const ValueElement *region_el = parameters->get("region_pct");
    if (region_el != nullptr && region_el->is_string()) {
        bool overflow = false;
        region = parse_region_pct(region_el->as_string(), static_cast<int32_t>(report_dims.width),
                                  static_cast<int32_t>(report_dims.height), &overflow);
        if (!region.has_value()) {
            fail(tool_status::invalid_input,
                 overflow ? "region_pct overflow"
                          : kimix::string("invalid region_pct: expected ") +
                                "\"x1,y1,x2,y2\" percentages (0-100)");
            return;
        }
    }

    if (region.has_value()) {
        ToolParams region_obj;
        region_obj.values["x"] = ValueElement::make_int(static_cast<int64_t>(region->x));
        region_obj.values["y"] = ValueElement::make_int(static_cast<int64_t>(region->y));
        region_obj.values["width"] = ValueElement::make_int(static_cast<int64_t>(region->width));
        region_obj.values["height"] = ValueElement::make_int(static_cast<int64_t>(region->height));
        result.values["region"] = ValueElement::make_object(
            std::make_shared<ToolParams>(std::move(region_obj)));
    }

    // Compression ladder plan.
    const kimix::string normalized = normalize_image_mime(ft.mime_type);
    const bool prefer_lossless = normalized == "image/png" || normalized == "image/webp";
    const auto ladder = build_ladder_plan(prefer_lossless, report_dims.width,
                                        report_dims.height, byte_budget);
    ValueElement::Array ladder_array;
    ladder_array.reserve(ladder.size());
    for (const auto &rung : ladder) {
        ToolParams rung_obj;
        rung_obj.values["format"] = ValueElement::make_string(
            rung.format == ladder_rung::encode_format::png ? "png" : "jpeg");
        rung_obj.values["edge"] = ValueElement::make_int(static_cast<int64_t>(rung.edge));
        rung_obj.values["quality"] = ValueElement::make_int(static_cast<int64_t>(rung.quality));
        ladder_array.push_back(ValueElement::make_object(
            std::make_shared<ToolParams>(std::move(rung_obj))));
    }
    result.values["ladder"] = ValueElement::make_array(std::move(ladder_array));

    // Mip-map pyramid and level selection.
    const auto mip_levels = mipmap_level_dims(report_dims.width, report_dims.height);
    ValueElement::Array mip_array;
    mip_array.reserve(mip_levels.size());
    for (const auto &level : mip_levels) {
        ToolParams level_obj;
        level_obj.values["width"] = ValueElement::make_int(static_cast<int64_t>(level.first));
        level_obj.values["height"] = ValueElement::make_int(static_cast<int64_t>(level.second));
        mip_array.push_back(ValueElement::make_object(
            std::make_shared<ToolParams>(std::move(level_obj))));
    }
    result.values["mipmap_levels"] = ValueElement::make_array(std::move(mip_array));

    const auto selected_mip = first_mipmap_level_for_edge(mip_levels, max_edge_px);
    result.values["selected_mip_level"] = ValueElement::make_int(
        selected_mip.has_value() ? static_cast<int64_t>(*selected_mip) : -1);

    // Payload builders.
    delivery_info delivery;
    delivery.kind = delivery_info::delivery_kind::untouched;
    if (region.has_value()) {
        delivery.kind = delivery_info::delivery_kind::crop;
        delivery.region = region;
        delivery.width = region->width;
        delivery.height = region->height;
        delivery.resized = false;
        delivery.mime_type = normalized;
    }

    const kimix::string media_note = build_media_note(
        ft.kind, ft.mime_type, file_size, dims, delivery);
    const kimix::string preview_line = build_preview_line(
        "image", report_dims.width, report_dims.height, file_size);
    result.values["media_note"] = ValueElement::make_string(media_note);
    result.values["preview_line"] =
        ValueElement::make_string(preview_line);

    if (!data_bytes.empty()) {
        const kimix::string data_url = to_data_url(ft.mime_type, data_bytes);
        result.values["data_url"] = ValueElement::make_string(data_url);
        // E1/E2 media out (read_media.py:469-484 ToolOk(output=wrapped,
        // message=note)): the model-visible text is the preview line plus the
        // wrap_media_part delimiters around the image part, and the note is
        // the <system> message. The dispatcher lifts the data_url out of the
        // payload into a real ContentPart media part, so the output byte
        // budget never applies to the media payload itself.
        kimix::string output = preview_line;
        const kimix::vector<std::pair<kimix::string, kimix::string>> attrs{
            {kimix::string("path"), kimix::string(path)}};
        output += format_media_tag("image", attrs);
        output += "</image>";
        result.values["output"] = ValueElement::make_string(std::move(output));
        result.values["message"] =
            ValueElement::make_string(media_note);
    }

    result.serialize(_last_result);
    // CLI display line: the format and the media note. The media
    // payload (data_url) is lifted out of the text channel by the
    // dispatcher, so it can never reach the terminal.
    display_str = tool_display_join(
        {tool_display_field(result, "mime_type"),
         tool_display_field(result, "message")});
}

} // namespace kimix::builtin_tools::read_image
