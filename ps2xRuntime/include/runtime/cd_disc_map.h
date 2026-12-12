#ifndef PS2_CD_DISC_MAP_H
#define PS2_CD_DISC_MAP_H

// MKSM: the map of a disc whose files were extracted, so that a read of the disc's own sectors needs no image. Each
// sector of the disc is in one range: a file's (served from the extracted file), stored (the few sectors that are in no
// file, kept in a side file: system area, volume descriptors, directories) or zero. Written by an installer that reads
// the image once (the WuShi launcher), read by the runtime (Support.h, readCdSectors), at <cd root>/disc.map with the
// stored sectors in <cd root>/disc.sectors. No dependencies beyond the standard library.
//
// disc.map, text:   "disc-map 1 <total sectors>"
//                   "F <lbn> <sectors> <bytes> <path>"   a file, its path relative to the cd root with '/'
//                   "S <lbn> <sectors> <first sector in disc.sectors>"
//                   "Z <lbn> <sectors>"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <istream>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

namespace PS2DiscMap
{
    constexpr uint32_t kSector = 2048;

    struct Range
    {
        enum Kind : uint8_t { File, Stored, Zero };
        Kind kind = Zero;
        uint32_t lbn = 0, sectors = 0;
        uint64_t bytes = 0;      // File: its size
        uint64_t blobSector = 0; // Stored: where in disc.sectors
        std::string path;        // File
    };

    struct Map
    {
        uint32_t totalSectors = 0;
        std::vector<Range> ranges; // by lbn, not overlapping

        static std::filesystem::path pathFor(const std::filesystem::path &root) { return root / "disc.map"; }
        static std::filesystem::path sectorsFor(const std::filesystem::path &root) { return root / "disc.sectors"; }

        const Range *find(uint32_t lbn) const
        {
            auto it = std::upper_bound(ranges.begin(), ranges.end(), lbn,
                                       [](uint32_t l, const Range &r) { return l < r.lbn; });
            if (it == ranges.begin())
                return nullptr;
            --it;
            return lbn < it->lbn + it->sectors ? &*it : nullptr;
        }

        void write(std::ostream &out) const
        {
            out << "disc-map 1 " << totalSectors << "\n";
            for (const Range &r : ranges)
            {
                if (r.kind == Range::File)
                    out << "F " << r.lbn << " " << r.sectors << " " << r.bytes << " " << r.path << "\n";
                else if (r.kind == Range::Stored)
                    out << "S " << r.lbn << " " << r.sectors << " " << r.blobSector << "\n";
                else
                    out << "Z " << r.lbn << " " << r.sectors << "\n";
            }
        }

        // false for another format or a map whose ranges overlap or pass the end
        bool read(std::istream &in)
        {
            ranges.clear();
            std::string line, magic;
            unsigned version = 0;
            if (!std::getline(in, line))
                return false;
            std::istringstream head(line);
            if (!(head >> magic >> version >> totalSectors) || magic != "disc-map" || version != 1)
                return false;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line.empty())
                    continue;
                std::istringstream fields(line);
                char kind = 0;
                Range r;
                fields >> kind >> r.lbn >> r.sectors;
                if (kind == 'F')
                {
                    r.kind = Range::File;
                    fields >> r.bytes;
                    fields.get(); // the space before the path, which may hold spaces
                    std::getline(fields, r.path);
                }
                else if (kind == 'S')
                {
                    r.kind = Range::Stored;
                    fields >> r.blobSector;
                }
                else if (kind == 'Z')
                    r.kind = Range::Zero;
                else
                    return false;
                if (fields.fail() || (r.kind == Range::File && r.path.empty()))
                    return false;
                ranges.push_back(std::move(r));
            }
            std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) { return a.lbn < b.lbn; });
            uint64_t end = 0;
            for (const Range &r : ranges)
            {
                if (r.lbn < end || uint64_t(r.lbn) + r.sectors > totalSectors)
                    return false;
                end = uint64_t(r.lbn) + r.sectors;
            }
            return true;
        }

        // Reads sectors [lbn, lbn + count) into dst (count * kSector bytes; the part of a file's last sector past its
        // end is zero). False when a sector is outside the map or a file cannot be read.
        bool readSectors(const std::filesystem::path &root, uint32_t lbn, uint32_t count, uint8_t *dst) const
        {
            std::memset(dst, 0, size_t(count) * kSector);
            uint32_t at = 0;
            while (at < count)
            {
                const uint32_t sector = lbn + at;
                const Range *r = find(sector);
                if (!r)
                    return false;
                const uint32_t inRange = sector - r->lbn;
                const uint32_t n = std::min(count - at, r->sectors - inRange);
                uint8_t *out = dst + size_t(at) * kSector;
                if (r->kind == Range::File)
                {
                    const uint64_t offset = uint64_t(inRange) * kSector;
                    const uint64_t want = std::min<uint64_t>(uint64_t(n) * kSector, r->bytes > offset ? r->bytes - offset : 0);
                    if (want && !readFile(root / std::filesystem::u8path(r->path), offset, out, size_t(want)))
                        return false;
                }
                else if (r->kind == Range::Stored)
                {
                    if (!readFile(sectorsFor(root), (r->blobSector + inRange) * kSector, out, size_t(n) * kSector))
                        return false;
                }
                at += n;
            }
            return true;
        }

        static bool readFile(const std::filesystem::path &file, uint64_t offset, uint8_t *dst, size_t size)
        {
            std::ifstream in(file, std::ios::binary);
            if (!in)
                return false;
            in.seekg(std::streamoff(offset));
            in.read(reinterpret_cast<char *>(dst), std::streamsize(size));
            return size_t(in.gcount()) == size;
        }
    };

    struct FileOnDisc
    {
        std::string path; // relative, '/' between folders
        uint32_t lbn = 0;
        uint64_t bytes = 0;
    };

    // Makes the map of a disc of totalSectors from its files; readSector(lbn, 2048-byte buffer) reads a sector of the
    // image for the sectors in no file: the non-zero ones are appended to blob (disc.sectors), the rest become Zero.
    inline bool build(std::vector<FileOnDisc> files, uint32_t totalSectors,
                      const std::function<bool(uint32_t, uint8_t *)> &readSector, Map &map, std::ostream &blob)
    {
        map = Map{};
        map.totalSectors = totalSectors;
        std::sort(files.begin(), files.end(), [](const FileOnDisc &a, const FileOnDisc &b) { return a.lbn < b.lbn; });
        std::vector<Range> fileRanges;
        uint64_t end = 0;
        for (const FileOnDisc &f : files)
        {
            const uint32_t sectors = uint32_t((f.bytes + kSector - 1) / kSector);
            if (!sectors || f.lbn < end || uint64_t(f.lbn) + sectors > totalSectors)
                continue; // empty, or sharing sectors with a file before it (served from that one)
            Range r;
            r.kind = Range::File;
            r.lbn = f.lbn;
            r.sectors = sectors;
            r.bytes = f.bytes;
            r.path = f.path;
            fileRanges.push_back(r);
            end = uint64_t(f.lbn) + sectors;
        }
        uint64_t blobSectors = 0;
        std::vector<uint8_t> sector(kSector);
        auto gap = [&](uint32_t from, uint32_t to) -> bool {
            for (uint32_t l = from; l < to; ++l)
            {
                if (!readSector(l, sector.data()))
                    return false;
                const bool zero = std::all_of(sector.begin(), sector.end(), [](uint8_t b) { return b == 0; });
                Range *last = map.ranges.empty() ? nullptr : &map.ranges.back();
                const Range::Kind kind = zero ? Range::Zero : Range::Stored;
                if (last && last->kind == kind && last->lbn + last->sectors == l)
                    ++last->sectors;
                else
                {
                    Range r;
                    r.kind = kind;
                    r.lbn = l;
                    r.sectors = 1;
                    r.blobSector = blobSectors;
                    map.ranges.push_back(r);
                }
                if (!zero)
                {
                    blob.write(reinterpret_cast<const char *>(sector.data()), kSector);
                    ++blobSectors;
                }
            }
            return bool(blob);
        };
        uint32_t at = 0;
        for (const Range &r : fileRanges)
        {
            if (!gap(at, r.lbn))
                return false;
            map.ranges.push_back(r);
            at = r.lbn + r.sectors;
        }
        return gap(at, totalSectors);
    }
}

#endif
