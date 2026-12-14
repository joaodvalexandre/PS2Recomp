#pragma once

// MKSM: the settings file of a game port, generic part (ps2_settings.cpp). A game registers its table before main()
// (a static initializer of its override module is early enough) with load(): the file is read, and each setting whose
// value differs from its default sets the environment variable it stands for, unless that variable is set already
// (the environment wins, for tests and for code that reads the variables). The game's menus change values and save().

#include "runtime/ps2_settings_ini.h"

#include <filesystem>
#include <string>
#include <vector>

namespace ps2_settings
{
    struct LoadResult
    {
        bool fileFound = false;
        std::vector<std::string> unknown; // keys of the file that are not in the table
        unsigned applied = 0;             // environment variables set from the file
    };

    // Registers the table and reads `file` (it may not exist yet). Call once.
    LoadResult load(const Table &table, const std::filesystem::path &file);

    const std::filesystem::path &path();
    // A setting's value from the environment (when its variable was set before load()), the file, or its default;
    // empty for an unknown key.
    std::string value(const std::string &key);
    // Changes a setting in memory; save() writes the file. False for an unknown key.
    bool setValue(const std::string &key, const std::string &value);
    // Writes every setting to the file (through a temporary file renamed over it). False when it cannot be written.
    bool save();
    // True when the setting's variable was set before load(): it wins over the file.
    bool overriddenByEnvironment(const std::string &key);

    // setenv / _putenv_s
    void putEnvironment(const char *name, const char *value);
}
