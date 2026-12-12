#ifndef PS2_GS_TEXTURE_PACK_INDEX_H
#define PS2_GS_TEXTURE_PACK_INDEX_H

// MKSM: the index of a texture replacement pack in PCSX2's format (GSTextureReplacements): the file names of a folder
// (recursively) or of a .zip, parsed with the shapes of ParseReplacementName, into a map from the name's fields to the
// file. Only names are read: a zip is read through its central directory (nothing is extracted or inflated), a folder
// through a directory walk. Standard C++ only.
//
// Name shapes (the stem before the last '.', then the extension png or dds in any case; the hex fields in either case):
//   <tex>-<clut>-r<W>x<H>-<bits>   palette texture, region of W x H texels (decimal)
//   <tex>-r<W>x<H>-<bits>          the same without palette
//   <tex>-<clut>-r<hex64>-<bits>   the old region encoding (and without <clut>); kept raw and decoded as the low 32
//   <tex>-r<hex64>-<bits>          bits width, the high 32 bits height: [inferred, check against PCSX2 on a pack that has one]
//   <tex>-<clut>-<bits>            palette texture, the whole texture
//   <tex>-<bits>                   direct-colour texture, the whole texture (CLUT hash 0)
// <tex> and <clut> are 1 to 16 hex digits, <bits> 1 to 8 (PCSX2 writes %08x). Anything else after the last field
// ("-mip1") makes the parse fail: such a file is counted in PackIndex::unparsed, never fatal.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace GSTexturePack
{
    struct ReplacementName
    {
        uint64_t texHash = 0;
        uint64_t clutHash = 0; // 0 without a palette
        uint32_t bits = 0;     // PSM in bits 0-5, TW 6-9, TH 10-13, TEXA in 15-31 (direct-colour formats with fmt > 0)
        bool hasPalette = false;
        bool hasRegion = false;
        bool oldRegionEncoding = false;
        uint64_t oldRegionRaw = 0;
        uint32_t regionWidth = 0;
        uint32_t regionHeight = 0;
        bool dds = false; // false: png

        uint32_t psm() const { return bits & 0x3f; }
        uint32_t tw() const { return (bits >> 6) & 0xf; }
        uint32_t th() const { return (bits >> 10) & 0xf; }
    };

    namespace detail
    {
        inline int hexValue(char c)
        {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'a' && c <= 'f')
                return c - 'a' + 10;
            if (c >= 'A' && c <= 'F')
                return c - 'A' + 10;
            return -1;
        }

        inline bool parseHex(std::string_view s, size_t maxDigits, uint64_t &out)
        {
            if (s.empty() || s.size() > maxDigits)
                return false;
            uint64_t v = 0;
            for (char c : s)
            {
                const int d = hexValue(c);
                if (d < 0)
                    return false;
                v = (v << 4) | uint64_t(d);
            }
            out = v;
            return true;
        }

        inline bool parseDec(std::string_view s, uint32_t &out)
        {
            if (s.empty() || s.size() > 9)
                return false;
            uint32_t v = 0;
            for (char c : s)
            {
                if (c < '0' || c > '9')
                    return false;
                v = v * 10 + uint32_t(c - '0');
            }
            out = v;
            return true;
        }

        inline std::string lower(std::string_view s)
        {
            std::string r(s);
            for (char &c : r)
                if (c >= 'A' && c <= 'Z')
                    c = char(c - 'A' + 'a');
            return r;
        }

        inline std::string_view baseName(std::string_view path)
        {
            const size_t p = path.find_last_of("/\\");
            return p == std::string_view::npos ? path : path.substr(p + 1);
        }

        // "r<W>x<H>" (decimal) or "r<hex64>" (old); false when the token is not a region at all
        inline bool parseRegionToken(std::string_view tok, ReplacementName &n)
        {
            if (tok.size() < 2 || tok[0] != 'r')
                return false;
            tok.remove_prefix(1);
            const size_t x = tok.find('x');
            if (x != std::string_view::npos)
            {
                uint32_t w = 0, h = 0;
                if (!parseDec(tok.substr(0, x), w) || !parseDec(tok.substr(x + 1), h))
                    return false;
                n.regionWidth = w;
                n.regionHeight = h;
                n.hasRegion = true;
                return true;
            }
            uint64_t raw = 0;
            if (!parseHex(tok, 16, raw))
                return false;
            n.oldRegionEncoding = true;
            n.oldRegionRaw = raw;
            // PCSX2's SourceRegion: min x, max x, min y, max y, signed 16-bit each, low to high; GetWidth/GetHeight
            n.regionWidth = uint32_t(int32_t(int16_t(uint16_t(raw >> 16))) - int32_t(int16_t(uint16_t(raw))));
            n.regionHeight = uint32_t(int32_t(int16_t(uint16_t(raw >> 48))) - int32_t(int16_t(uint16_t(raw >> 32))));
            n.hasRegion = true;
            return true;
        }
    } // namespace detail

    // True when the file name (a path is allowed, only its last component is read) is a replacement texture name.
    inline bool parseReplacementName(std::string_view path, ReplacementName &out)
    {
        const std::string_view name = detail::baseName(path);
        const size_t dot = name.find_last_of('.');
        if (dot == std::string_view::npos || dot == 0)
            return false;
        const std::string ext = detail::lower(name.substr(dot + 1));
        ReplacementName n;
        if (ext == "png")
            n.dds = false;
        else if (ext == "dds")
            n.dds = true;
        else
            return false;
        const std::string_view stem = name.substr(0, dot);

        std::vector<std::string_view> tok;
        size_t start = 0;
        for (;;)
        {
            const size_t d = stem.find('-', start);
            if (d == std::string_view::npos)
            {
                tok.push_back(stem.substr(start));
                break;
            }
            tok.push_back(stem.substr(start, d - start));
            start = d + 1;
        }
        if (tok.size() < 2 || tok.size() > 4)
            return false;

        uint64_t v = 0;
        if (!detail::parseHex(tok.front(), 16, n.texHash) || !detail::parseHex(tok.back(), 8, v))
            return false;
        n.bits = uint32_t(v) & ~(1u << 14); // RemoveUnusedBits: bit 14 (the old TCC) is cleared after every parse
        // the middle tokens: [clut] [region] in this order
        size_t i = 1;
        const size_t end = tok.size() - 1;
        if (i < end && tok[i].empty())
            return false;
        if (i < end && tok[i][0] != 'r') // a token that starts with 'r' cannot be hex: it is the region
        {
            if (!detail::parseHex(tok[i], 16, n.clutHash))
                return false;
            n.hasPalette = true;
            ++i;
        }
        if (i < end)
        {
            if (!detail::parseRegionToken(tok[i], n))
                return false;
            ++i;
        }
        if (i != end)
            return false;
        out = n;
        return true;
    }

    // What names a texture: the fields of the name without the extension or the file
    struct Key
    {
        uint64_t texHash = 0, clutHash = 0;
        uint32_t bits = 0, regionWidth = 0, regionHeight = 0;
        bool operator<(const Key &o) const
        {
            return std::tie(texHash, clutHash, bits, regionWidth, regionHeight) <
                   std::tie(o.texHash, o.clutHash, o.bits, o.regionWidth, o.regionHeight);
        }
        bool operator==(const Key &o) const
        {
            return !(*this < o) && !(o < *this);
        }
    };

    inline Key keyOf(const ReplacementName &n)
    {
        return {n.texHash, n.clutHash, n.bits, n.regionWidth, n.regionHeight};
    }

    struct Entry
    {
        std::string path;           // relative path in the folder, or the zip entry's name
        bool inZip = false;
        bool dds = false;
        uint64_t size = 0;          // bytes on disk, or the entry's uncompressed size
        int64_t time = 0;           // MKSM: folder only, the file's last write time (the cache's fingerprint)
        uint64_t compressedSize = 0; // zip only
        uint16_t method = 0;        // zip only: 0 stored, 8 deflated
        uint64_t localHeaderOffset = 0; // zip only
        bool hasPalette = false;
    };

    class PackIndex
    {
    public:
        std::map<Key, Entry> entries;
        size_t filesSeen = 0;     // every file looked at
        size_t ignored = 0;       // not a .png or .dds
        size_t unparsed = 0;      // a .png or .dds whose name is not a replacement name
        size_t duplicates = 0;    // a second file for a key (the first one is kept)
        std::vector<std::string> unparsedNames; // the first ones, for the report
        static constexpr size_t kMaxUnparsedNames = 200;

        // Adds one file by its name. Returns true when it became an entry.
        bool addFile(const std::string &path, const Entry &info)
        {
            ++filesSeen;
            const std::string_view base = detail::baseName(path);
            const size_t dot = base.find_last_of('.');
            const std::string ext = dot == std::string_view::npos ? std::string() : detail::lower(base.substr(dot + 1));
            if (ext != "png" && ext != "dds")
            {
                ++ignored;
                return false;
            }
            ReplacementName n;
            if (!parseReplacementName(path, n))
            {
                ++unparsed;
                if (unparsedNames.size() < kMaxUnparsedNames)
                    unparsedNames.push_back(path);
                return false;
            }
            Entry e = info;
            e.path = path;
            e.dds = n.dds;
            e.hasPalette = n.hasPalette;
            const auto r = entries.emplace(keyOf(n), std::move(e));
            if (!r.second)
            {
                ++duplicates;
                return false;
            }
            return true;
        }

        const Entry *find(const Key &k) const
        {
            const auto it = entries.find(k);
            return it == entries.end() ? nullptr : &it->second;
        }
    };

    // Every regular file under a folder (recursively; unreadable folders are skipped).
    inline bool scanFolder(const std::filesystem::path &root, PackIndex &index)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (!fs::is_directory(root, ec))
            return false;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), endIt;
        for (; !ec && it != endIt; it.increment(ec))
        {
            std::error_code e2;
            if (!it->is_regular_file(e2))
                continue;
            Entry info;
            info.size = uint64_t(it->file_size(e2));
            info.time = int64_t(it->last_write_time(e2).time_since_epoch().count());
            std::string rel;
            try
            {
                rel = it->path().lexically_relative(root).generic_string();
            }
            catch (const std::exception &)
            {
                continue; // a name the narrow code page cannot hold (never a pack name: those are hex)
            }
            index.addFile(rel, info);
        }
        return true;
    }

    // ---- zip: the central directory only ----

    struct ZipEntryInfo
    {
        std::string name;
        uint16_t method = 0;
        uint64_t compressedSize = 0, size = 0, localHeaderOffset = 0;
    };

    // Reads n bytes at an offset; false when out of range.
    using ZipReader = std::function<bool(uint64_t offset, void *buffer, size_t n)>;

    namespace detail
    {
        inline uint16_t rd16(const uint8_t *p) { return uint16_t(p[0] | (p[1] << 8)); }
        inline uint32_t rd32(const uint8_t *p) { return uint32_t(rd16(p)) | (uint32_t(rd16(p + 2)) << 16); }
        inline uint64_t rd64(const uint8_t *p) { return uint64_t(rd32(p)) | (uint64_t(rd32(p + 4)) << 32); }
    } // namespace detail

    // Lists a zip's entries (directories, names ending in '/', are left out). Handles zip64 and a comment after the
    // end record. On failure returns false and says why in `error`.
    inline bool readZipDirectory(const ZipReader &read, uint64_t totalSize, std::vector<ZipEntryInfo> &out, std::string &error)
    {
        using namespace detail;
        out.clear();
        if (totalSize < 22)
        {
            error = "too small for a zip";
            return false;
        }
        // end of central directory: the last 22 bytes up to a 64 KiB comment
        const uint64_t tailLen = std::min<uint64_t>(totalSize, 22 + 65535);
        std::vector<uint8_t> tail(static_cast<size_t>(tailLen));
        if (!read(totalSize - tailLen, tail.data(), tail.size()))
        {
            error = "cannot read the end of the file";
            return false;
        }
        size_t eocd = SIZE_MAX;
        for (size_t i = tail.size() - 22 + 1; i-- > 0;)
        {
            if (rd32(&tail[i]) == 0x06054b50u && i + 22 + rd16(&tail[i + 20]) <= tail.size())
            {
                eocd = i;
                break;
            }
        }
        if (eocd == SIZE_MAX)
        {
            error = "no end of central directory record";
            return false;
        }
        const uint8_t *e = &tail[eocd];
        uint64_t count = rd16(e + 10);
        uint64_t cdSize = rd32(e + 12);
        uint64_t cdOffset = rd32(e + 16);
        if (count == 0xffff || cdSize == 0xffffffffu || cdOffset == 0xffffffffu)
        {
            // zip64: the locator sits right before the end record
            const uint64_t eocdPos = totalSize - tailLen + eocd;
            uint8_t loc[20];
            if (eocdPos < 20 || !read(eocdPos - 20, loc, sizeof loc) || rd32(loc) != 0x07064b50u)
            {
                error = "zip64 end record locator missing";
                return false;
            }
            uint8_t z[56];
            if (!read(rd64(loc + 8), z, sizeof z) || rd32(z) != 0x06064b50u)
            {
                error = "zip64 end record unreadable";
                return false;
            }
            count = rd64(z + 32);
            cdSize = rd64(z + 40);
            cdOffset = rd64(z + 48);
        }
        if (cdOffset > totalSize || cdSize > totalSize - cdOffset || cdSize > (uint64_t(1) << 31))
        {
            error = "central directory out of range";
            return false;
        }
        std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
        if (cdSize && !read(cdOffset, cd.data(), cd.size()))
        {
            error = "cannot read the central directory";
            return false;
        }
        size_t p = 0;
        for (uint64_t k = 0; k < count; ++k)
        {
            if (p + 46 > cd.size() || rd32(&cd[p]) != 0x02014b50u)
            {
                error = "bad central directory entry";
                return false;
            }
            const uint8_t *h = &cd[p];
            ZipEntryInfo z;
            z.method = rd16(h + 10);
            z.compressedSize = rd32(h + 20);
            z.size = rd32(h + 24);
            const size_t nlen = rd16(h + 28), elen = rd16(h + 30), clen = rd16(h + 32);
            z.localHeaderOffset = rd32(h + 42);
            if (p + 46 + nlen + elen + clen > cd.size())
            {
                error = "central directory entry past its end";
                return false;
            }
            z.name.assign(reinterpret_cast<const char *>(h + 46), nlen);
            // zip64 extra field (id 1): the values that are 0xFFFFFFFF, in this order
            const uint8_t *x = h + 46 + nlen;
            for (size_t q = 0; q + 4 <= elen;)
            {
                const uint16_t id = rd16(x + q), len = rd16(x + q + 2);
                if (q + 4 + len > elen)
                    break;
                if (id == 1)
                {
                    size_t o = q + 4;
                    auto take = [&](uint64_t &v, bool wanted)
                    {
                        if (wanted && o + 8 <= q + 4 + len)
                        {
                            v = rd64(x + o);
                            o += 8;
                        }
                    };
                    take(z.size, rd32(h + 24) == 0xffffffffu);
                    take(z.compressedSize, rd32(h + 20) == 0xffffffffu);
                    take(z.localHeaderOffset, rd32(h + 42) == 0xffffffffu);
                }
                q += 4 + len;
            }
            p += 46 + nlen + elen + clen;
            if (!z.name.empty() && z.name.back() != '/')
                out.push_back(std::move(z));
        }
        return true;
    }

    inline bool scanZip(const std::filesystem::path &file, PackIndex &index, std::string &error)
    {
        std::ifstream in(file, std::ios::binary);
        if (!in)
        {
            error = "cannot open the file";
            return false;
        }
        in.seekg(0, std::ios::end);
        const uint64_t total = uint64_t(in.tellg());
        const ZipReader read = [&in, total](uint64_t off, void *buf, size_t n)
        {
            if (off > total || n > total - off)
                return false;
            in.clear();
            in.seekg(std::streamoff(off));
            in.read(static_cast<char *>(buf), std::streamsize(n));
            return bool(in);
        };
        std::vector<ZipEntryInfo> entries;
        if (!readZipDirectory(read, total, entries, error))
            return false;
        for (const ZipEntryInfo &z : entries)
        {
            Entry info;
            info.inZip = true;
            info.size = z.size;
            info.compressedSize = z.compressedSize;
            info.method = z.method;
            info.localHeaderOffset = z.localHeaderOffset;
            index.addFile(z.name, info);
        }
        return true;
    }

    // A folder or a .zip file.
    inline bool scanPack(const std::filesystem::path &path, PackIndex &index, std::string &error)
    {
        std::error_code ec;
        if (std::filesystem::is_directory(path, ec))
            return scanFolder(path, index) ? true : (error = "cannot read the folder", false);
        return scanZip(path, index, error);
    }
} // namespace GSTexturePack

#endif
