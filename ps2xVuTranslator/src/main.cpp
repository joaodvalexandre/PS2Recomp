// vu1gen: ahead-of-time translator of the game's VU1 and VU0 programs.
//
//   vu1gen --elf <SLES_535.24> [--images <config/vu1_images.txt>] [--vu0-images <config/vu0_images.txt>]
//          [--listing <folder>] [--out <folder>] [--report <file>]
//
// Reads the images the configurations name from the game ELF (at least one configuration), checks them against the
// configurations' hashes and decodes every pair. --listing writes listing_<image>.txt and usage_<image>.txt there.
// --out analyses every image (control flow and timing, vu_flow.h) and writes the translation: vu1n_<image>.cpp per
// VU1 image and vu1n_table.cpp, vu0n_<image>.cpp per VU0 image and vu0n_table.cpp (both tables always, empty for a
// unit without a configuration). --report writes what the analysis found. All of them quote the game's microcode:
// folders outside the repository.
#include "images.h"
#include "listing.h"
#include "vu_decode.h"
#include "vu_emit.h"
#include "vu_flow.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace
{
    int usage()
    {
        std::fprintf(stderr, "usage: vu1gen --elf <game ELF> [--images <config/vu1_images.txt>] [--vu0-images <config/vu0_images.txt>] "
                             "[--listing <folder>] [--out <folder>] [--report <file>]\n");
        return 2;
    }

    // One configuration file and what was made of it.
    struct Unit
    {
        std::string path;
        vu1gen::ImagesConfig config;
        std::vector<vu1gen::Image> images;
        std::vector<vu1gen::ProgramFlow> programs;
    };

    bool listImages(const Unit &unit, const std::string &listingDir, std::string &error)
    {
        for (const vu1gen::Image &image : unit.images)
        {
            const vu1gen::ImageConfig &imageConfig = *image.config;
            const std::vector<vu1gen::Pair> pairs = vu1gen::decodeProgram(image.code.data(), image.code.size(), imageConfig.unit);
            uint32_t reservedOwn = 0;
            uint32_t reservedAll = 0;
            for (const vu1gen::Pair &pair : pairs)
            {
                if (!pair.reserved)
                    continue;
                ++reservedAll;
                if (imageConfig.ownPairs == 0u || pair.index() < imageConfig.ownPairs)
                    ++reservedOwn;
            }
            if (imageConfig.unit == vu1gen::VuUnit::Vu1)
                std::printf("image %-6s ELF 0x%06X  hash %016llX%s  pairs %u (own %u)  reserved %u (own %u)  MSCAL entries %u  subroutines %u\n",
                            imageConfig.name.c_str(), imageConfig.elfAddress, static_cast<unsigned long long>(image.hash),
                            imageConfig.hasHash ? "" : " (not checked)", static_cast<unsigned>(pairs.size()), imageConfig.ownPairs,
                            reservedAll, reservedOwn, static_cast<unsigned>(imageConfig.mscalEntries.size()),
                            static_cast<unsigned>(imageConfig.subroutines.size()));
            else
                std::printf("image %-6s VU0, %u pieces  hash %016llX%s  pairs %u (own %u)  reserved %u (own %u)  VCALLMS entries %u  subroutines %u\n",
                            imageConfig.name.c_str(), static_cast<unsigned>(imageConfig.pieces.size()),
                            static_cast<unsigned long long>(image.hash), imageConfig.hasHash ? "" : " (not checked)",
                            static_cast<unsigned>(pairs.size()), imageConfig.ownPairs, reservedAll, reservedOwn,
                            static_cast<unsigned>(imageConfig.mscalEntries.size()), static_cast<unsigned>(imageConfig.subroutines.size()));

            if (!listingDir.empty())
            {
                const std::string base = (std::filesystem::path(listingDir) / "").string();
                if (!vu1gen::writeFileIfChanged(base + "listing_" + imageConfig.name + ".txt", vu1gen::rawListing(imageConfig, pairs), error) ||
                    !vu1gen::writeFileIfChanged(base + "usage_" + imageConfig.name + ".txt", vu1gen::usageListing(pairs), error))
                    return false;
            }
        }
        return true;
    }

    bool analyzeUnit(Unit &unit, std::string &report, std::string &error)
    {
        unit.programs.assign(unit.images.size(), vu1gen::ProgramFlow{});
        for (size_t index = 0; index < unit.images.size(); ++index)
        {
            if (!vu1gen::analyzeProgram(unit.images[index], unit.programs[index], error))
            {
                error = "image " + unit.images[index].config->name + ": " + error;
                return false;
            }
            report += vu1gen::flowReport(unit.programs[index]);
            uint32_t handled = 0;
            for (const auto &[pc, entry] : unit.programs[index].entries)
                handled += entry.handled ? 1u : 0u;
            std::printf("image %-6s %llu states, %u entries, %u handled, %u pairs emitted\n",
                        unit.images[index].config->name.c_str(), static_cast<unsigned long long>(unit.programs[index].states),
                        static_cast<unsigned>(unit.programs[index].entries.size()), handled,
                        static_cast<unsigned>(unit.programs[index].emitPcs.size()));
        }
        return true;
    }

    // vu1n_<image>.cpp and vu1n_table.cpp, or vu0n_<image>.cpp and vu0n_table.cpp.
    bool emitUnit(const Unit &unit, vu1gen::VuUnit kind, const std::string &base, std::string &error)
    {
        const char *prefix = kind == vu1gen::VuUnit::Vu1 ? "vu1n_" : "vu0n_";
        std::vector<const vu1gen::ProgramFlow *> table;
        for (size_t index = 0; index < unit.images.size(); ++index)
        {
            const std::string source = vu1gen::emitProgram(unit.images[index], unit.programs[index]);
            if (!vu1gen::writeFileIfChanged(base + prefix + unit.images[index].config->name + ".cpp", source, error))
                return false;
            table.push_back(&unit.programs[index]);
        }
        const std::string source = kind == vu1gen::VuUnit::Vu1 ? vu1gen::emitTable(table) : vu1gen::emitVu0Table(table);
        return vu1gen::writeFileIfChanged(base + prefix + "table.cpp", source, error);
    }
}

int main(int argc, char **argv)
{
    std::string elfPath;
    Unit vu1;
    Unit vu0;
    std::string listingDir;
    std::string outDir;
    std::string reportPath;
    for (int index = 1; index < argc; ++index)
    {
        const std::string argument = argv[index];
        std::string *value = nullptr;
        if (argument == "--elf")
            value = &elfPath;
        else if (argument == "--images")
            value = &vu1.path;
        else if (argument == "--vu0-images")
            value = &vu0.path;
        else if (argument == "--listing")
            value = &listingDir;
        else if (argument == "--out")
            value = &outDir;
        else if (argument == "--report")
            value = &reportPath;
        if (!value || index + 1 >= argc)
        {
            std::fprintf(stderr, "vu1gen: unknown or incomplete argument '%s'\n", argument.c_str());
            return usage();
        }
        *value = argv[++index];
    }
    if (elfPath.empty() || (vu1.path.empty() && vu0.path.empty()))
        return usage();

    std::string error;
    std::vector<uint8_t> elf;
    if (!vu1gen::readFile(elfPath, elf, error))
    {
        std::fprintf(stderr, "vu1gen: %s\n", error.c_str());
        return 1;
    }
    for (Unit *unit : {&vu1, &vu0})
    {
        if (unit->path.empty())
            continue;
        if (!vu1gen::loadImagesConfig(unit->path, unit->config, error))
        {
            std::fprintf(stderr, "vu1gen: %s\n", error.c_str());
            return 1;
        }
        const vu1gen::VuUnit expected = unit == &vu1 ? vu1gen::VuUnit::Vu1 : vu1gen::VuUnit::Vu0;
        if (unit->config.unit != expected)
        {
            std::fprintf(stderr, "vu1gen: %s: %s\n", unit->path.c_str(),
                         expected == vu1gen::VuUnit::Vu1 ? "a VU0 configuration given to --images" : "--vu0-images needs a file with 'unit vu0'");
            return 1;
        }
        if (!vu1gen::loadImages(unit->config, elf, unit->images, error))
        {
            std::fprintf(stderr, "vu1gen: %s\n", error.c_str());
            return 1;
        }
    }

    if (!listingDir.empty())
    {
        std::error_code code;
        std::filesystem::create_directories(listingDir, code);
    }
    for (const Unit *unit : {&vu1, &vu0})
    {
        if (!listImages(*unit, listingDir, error))
        {
            std::fprintf(stderr, "vu1gen: %s\n", error.c_str());
            return 1;
        }
    }

    if (outDir.empty() && reportPath.empty())
        return 0;
    std::string report;
    for (Unit *unit : {&vu1, &vu0})
    {
        if (!analyzeUnit(*unit, report, error))
        {
            std::fprintf(stderr, "vu1gen: %s\n", error.c_str());
            return 1;
        }
    }
    if (!reportPath.empty())
    {
        std::error_code code;
        const std::filesystem::path parent = std::filesystem::path(reportPath).parent_path();
        if (!parent.empty())
            std::filesystem::create_directories(parent, code);
    }
    if (!reportPath.empty() && !vu1gen::writeFileIfChanged(reportPath, report, error))
    {
        std::fprintf(stderr, "vu1gen: %s\n", error.c_str());
        return 1;
    }
    if (outDir.empty())
        return 0;
    std::error_code code;
    std::filesystem::create_directories(outDir, code);
    const std::string base = (std::filesystem::path(outDir) / "").string();
    try
    {
        if (emitUnit(vu1, vu1gen::VuUnit::Vu1, base, error))
            emitUnit(vu0, vu1gen::VuUnit::Vu0, base, error);
    }
    catch (const std::exception &exception)
    {
        error = exception.what();
    }
    if (!error.empty())
    {
        std::fprintf(stderr, "vu1gen: %s\n", error.c_str());
        return 1;
    }
    return 0;
}
