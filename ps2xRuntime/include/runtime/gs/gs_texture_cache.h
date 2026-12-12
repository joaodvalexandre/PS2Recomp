#ifndef PS2_GS_TEXTURE_CACHE_H
#define PS2_GS_TEXTURE_CACHE_H

// MKSM: the cache of a texture replacement pack: its pictures made ready for the GPU ahead of time (by a tool, the
// game's launcher, when the pack is installed), so the game reads a picture's bytes and makes an image of them, with
// no PNG decode and no mipmaps made while it runs. One file beside the pack's folder (`<folder>.cache`):
//
//   FileHeader (64 bytes) | the pictures' data, each its levels from the largest down | FileEntry[count] (64 bytes each)
//
// little-endian. An entry is named by the fields of a pack name (GSTexturePack::Key). The header's fingerprint is that
// of the pack it was made from (the names, sizes and times of its files, fingerprint()): a pack changed since makes the
// cache out of date, and the game reads the pack's PNGs instead. Standard C++ only (the launcher builds it).

#include "gs_texture_pack_index.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace GSTextureCache
{
    constexpr char kMagic[8] = {'W', 'S', 'H', 'D', 'C', 'A', 'C', 'H'};
    constexpr uint32_t kVersion = 1;

    enum Format : uint32_t
    {
        BC7 = 1,   // VK_FORMAT_BC7_UNORM_BLOCK: 16 bytes for each 4x4 block, partial blocks at the edges padded
        RGBA8 = 2, // VK_FORMAT_R8G8B8A8_UNORM
    };

    struct FileHeader
    {
        char magic[8];
        uint32_t version;
        uint32_t count;
        uint64_t fingerprint;
        uint64_t indexOffset;
        uint64_t reserved[4];
    };
    static_assert(sizeof(FileHeader) == 64, "the cache header is 64 bytes");

    struct FileEntry
    {
        uint64_t texHash, clutHash;
        uint32_t bits, regionWidth, regionHeight;
        uint32_t width, height, levels, format, reserved;
        uint64_t offset, size; // the data of every level, from the start of the file
    };
    static_assert(sizeof(FileEntry) == 64, "a cache entry is 64 bytes");

    inline GSTexturePack::Key keyOf(const FileEntry &e)
    {
        return {e.texHash, e.clutHash, e.bits, e.regionWidth, e.regionHeight};
    }

    // Levels of a full chain down to 1x1.
    inline uint32_t levelCount(uint32_t width, uint32_t height)
    {
        uint32_t n = 1;
        for (uint32_t m = std::max(width, height); m > 1; m >>= 1)
            ++n;
        return n;
    }

    inline uint32_t levelWidth(uint32_t width, uint32_t level) { return std::max<uint32_t>(1u, width >> level); }
    inline uint32_t levelHeight(uint32_t height, uint32_t level) { return std::max<uint32_t>(1u, height >> level); }

    inline uint64_t levelBytes(Format format, uint32_t width, uint32_t height)
    {
        if (format == BC7)
            return uint64_t((width + 3) / 4) * ((height + 3) / 4) * 16u;
        return uint64_t(width) * height * 4u;
    }

    inline uint64_t imageBytes(Format format, uint32_t width, uint32_t height, uint32_t levels)
    {
        uint64_t n = 0;
        for (uint32_t l = 0; l < levels; ++l)
            n += levelBytes(format, levelWidth(width, l), levelHeight(height, l));
        return n;
    }

    // The pack's fingerprint: its pictures' paths, sizes and times, in key order (FNV-1a).
    inline uint64_t fingerprint(const GSTexturePack::PackIndex &index)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        auto add = [&](const void *p, size_t n) {
            const auto *b = static_cast<const uint8_t *>(p);
            for (size_t i = 0; i < n; ++i)
                h = (h ^ b[i]) * 0x100000001b3ull;
        };
        for (const auto &e : index.entries)
        {
            add(e.second.path.data(), e.second.path.size());
            add(&e.second.size, sizeof e.second.size);
            add(&e.second.time, sizeof e.second.time);
        }
        return h;
    }

    // The cache file of a pack folder: `<folder>.cache` beside it.
    inline std::filesystem::path pathFor(const std::filesystem::path &packFolder)
    {
        std::filesystem::path p = packFolder;
        if (!p.has_filename())
            p = p.parent_path(); // a trailing separator
        p += ".cache";
        return p;
    }

    // MKSM: the pictures used in each scene of the game (a room, a menu), learned while it plays and kept beside the pack
    // (`<folder>.scenes`, a line "scene tex clut bits width height" in hex for each), so that entering a scene again loads
    // them ahead. Keys the pack no longer has are left out when read.
    struct Scenes
    {
        std::map<unsigned, std::set<GSTexturePack::Key>> keys;

        static std::filesystem::path pathFor(const std::filesystem::path &packFolder)
        {
            std::filesystem::path p = packFolder;
            if (!p.has_filename())
                p = p.parent_path();
            p += ".scenes";
            return p;
        }

        // Reads the lines of a file; returns how many pictures were read.
        size_t read(std::istream &in, const GSTexturePack::PackIndex &index)
        {
            size_t n = 0;
            std::string line;
            while (std::getline(in, line))
            {
                std::istringstream fields(line);
                unsigned scene = 0;
                GSTexturePack::Key k;
                if (fields >> std::hex >> scene >> k.texHash >> k.clutHash >> k.bits >> k.regionWidth >> k.regionHeight &&
                    index.find(k) && keys[scene].insert(k).second)
                    ++n;
            }
            return n;
        }

        // A picture used in a scene; true (and its line written to `out`) when it is new there.
        bool learn(unsigned scene, const GSTexturePack::Key &k, std::ostream *out)
        {
            if (!keys[scene].insert(k).second)
                return false;
            if (out)
            {
                *out << std::hex << scene << ' ' << k.texHash << ' ' << k.clutHash << ' ' << k.bits << ' '
                     << k.regionWidth << ' ' << k.regionHeight << std::dec << '\n';
                out->flush();
            }
            return true;
        }

        const std::set<GSTexturePack::Key> *find(unsigned scene) const
        {
            const auto it = keys.find(scene);
            return it == keys.end() ? nullptr : &it->second;
        }
    };

    // Writes a cache: begin(), add() for each picture (from any thread, one at a time inside), finish().
    class Writer
    {
    public:
        bool begin(const std::filesystem::path &file, uint64_t packFingerprint, std::string &error)
        {
            path_ = file;
            fingerprint_ = packFingerprint;
            out_.open(file, std::ios::binary | std::ios::trunc);
            if (!out_)
            {
                error = "cannot write " + file.string();
                return false;
            }
            FileHeader h{};
            out_.write(reinterpret_cast<const char *>(&h), sizeof h); // written again by finish()
            offset_ = sizeof h;
            return bool(out_);
        }

        bool add(const GSTexturePack::Key &key, Format format, uint32_t width, uint32_t height, uint32_t levels,
                 const std::vector<uint8_t> &data)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (data.size() != imageBytes(format, width, height, levels))
                return false;
            FileEntry e{};
            e.texHash = key.texHash;
            e.clutHash = key.clutHash;
            e.bits = key.bits;
            e.regionWidth = key.regionWidth;
            e.regionHeight = key.regionHeight;
            e.width = width;
            e.height = height;
            e.levels = levels;
            e.format = format;
            e.offset = offset_;
            e.size = data.size();
            out_.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
            if (!out_)
                return false;
            offset_ += data.size();
            entries_.push_back(e);
            return true;
        }

        bool finish(std::string &error)
        {
            std::sort(entries_.begin(), entries_.end(), [](const FileEntry &a, const FileEntry &b) {
                return keyOf(a) < keyOf(b);
            });
            out_.write(reinterpret_cast<const char *>(entries_.data()), std::streamsize(entries_.size() * sizeof(FileEntry)));
            FileHeader h{};
            std::memcpy(h.magic, kMagic, sizeof h.magic);
            h.version = kVersion;
            h.count = uint32_t(entries_.size());
            h.fingerprint = fingerprint_;
            h.indexOffset = offset_;
            out_.seekp(0);
            out_.write(reinterpret_cast<const char *>(&h), sizeof h);
            out_.close();
            if (out_.fail())
            {
                error = "cannot finish " + path_.string();
                return false;
            }
            return true;
        }

        size_t count() const { return entries_.size(); }

    private:
        std::filesystem::path path_;
        std::ofstream out_;
        std::mutex mutex_;
        std::vector<FileEntry> entries_;
        uint64_t offset_ = 0, fingerprint_ = 0;
    };

    // Reads a cache: open() checks it against the pack's fingerprint, find() a picture, read() its data.
    class Reader
    {
    public:
        bool open(const std::filesystem::path &file, uint64_t packFingerprint, std::string &error)
        {
            std::ifstream in(file, std::ios::binary);
            if (!in)
            {
                error = "no cache";
                return false;
            }
            in.seekg(0, std::ios::end);
            const uint64_t fileSize = uint64_t(in.tellg());
            in.seekg(0);
            FileHeader h{};
            in.read(reinterpret_cast<char *>(&h), sizeof h);
            if (!in || std::memcmp(h.magic, kMagic, sizeof h.magic) != 0 || h.version != kVersion)
            {
                error = "not a cache of this version";
                return false;
            }
            if (h.fingerprint != packFingerprint)
            {
                error = "made from another state of the pack";
                return false;
            }
            if (h.indexOffset < sizeof h || h.indexOffset + uint64_t(h.count) * sizeof(FileEntry) > fileSize)
            {
                error = "cut short";
                return false;
            }
            std::vector<FileEntry> list(h.count);
            in.seekg(std::streamoff(h.indexOffset));
            in.read(reinterpret_cast<char *>(list.data()), std::streamsize(list.size() * sizeof(FileEntry)));
            if (!in)
            {
                error = "index unreadable";
                return false;
            }
            entries_.clear();
            for (const FileEntry &e : list)
            {
                if (e.offset < sizeof h || e.offset + e.size > h.indexOffset || !e.width || !e.height || !e.levels ||
                    (e.format != BC7 && e.format != RGBA8) ||
                    e.size != imageBytes(Format(e.format), e.width, e.height, e.levels))
                    continue; // never trusted: a damaged entry is left out, its PNG used
                entries_.emplace(keyOf(e), e);
            }
            path_ = file;
            dataBytes_ = h.indexOffset - sizeof h;
            return true;
        }

        const FileEntry *find(const GSTexturePack::Key &key) const
        {
            const auto it = entries_.find(key);
            return it == entries_.end() ? nullptr : &it->second;
        }

        // MKSM: patch 0095: the cache file in memory (mapped by the caller, the whole file from its first byte): the
        // pictures are copied from it instead of read from the file.
        void useMemory(const uint8_t *base, uint64_t size)
        {
            memory_ = base;
            memorySize_ = size;
        }

        // Reads a picture's data (one thread at a time per Reader).
        bool read(const FileEntry &e, std::vector<uint8_t> &data)
        {
            if (memory_ && e.offset + e.size <= memorySize_) // MKSM: patch 0095
            {
                data.assign(memory_ + e.offset, memory_ + e.offset + e.size);
                return true;
            }
            if (!in_.is_open())
                in_.open(path_, std::ios::binary);
            data.resize(size_t(e.size));
            in_.clear();
            in_.seekg(std::streamoff(e.offset));
            in_.read(reinterpret_cast<char *>(data.data()), std::streamsize(data.size()));
            return bool(in_);
        }

        size_t count() const { return entries_.size(); }
        uint64_t dataBytes() const { return dataBytes_; }

    private:
        std::filesystem::path path_;
        std::map<GSTexturePack::Key, FileEntry> entries_;
        std::ifstream in_;
        uint64_t dataBytes_ = 0;
        const uint8_t *memory_ = nullptr; // MKSM: patch 0095
        uint64_t memorySize_ = 0;
    };
}

#endif
