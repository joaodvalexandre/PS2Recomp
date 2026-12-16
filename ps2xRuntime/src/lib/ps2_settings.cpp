// MKSM: the settings file of a game port, see runtime/ps2_settings.h

#include "runtime/ps2_settings.h"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <system_error>

namespace ps2_settings
{
    namespace
    {
        struct State
        {
            const Table *table = nullptr;
            std::filesystem::path path;
            std::map<std::string, std::string> values;   // from the file or changed since
            std::map<std::string, bool> fromEnvironment; // the variable was set before load()
        };

        // Made on first use: load() runs from a game's static initializer, which may come before this file's own
        // (the order between translation units is not set; with MSVC the game's ran first and found the maps unmade).
        State &state()
        {
            static State s;
            return s;
        }
    }

    void putEnvironment(const char *name, const char *value)
    {
#ifdef _WIN32
        _putenv_s(name, value);
#else
        setenv(name, value, 1);
#endif
    }

    LoadResult load(const Table &table, const std::filesystem::path &file)
    {
        LoadResult result;
        state().table = &table;
        state().path = file;
        state().values.clear();
        state().fromEnvironment.clear();
        for (size_t i = 0; i < table.count; ++i)
        {
            const Setting &setting = table.settings[i];
            state().fromEnvironment[setting.key] = *setting.environment && std::getenv(setting.environment) != nullptr;
        }

        std::ifstream in(state().path, std::ios::binary);
        if (!in)
            return result;
        result.fileFound = true;
        const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const Parsed parsed = parseText(table, content);
        result.unknown = parsed.unknown;
        for (const auto &[key, text] : parsed.values)
        {
            state().values[key] = text;
            const Setting *setting = findSetting(table, key);
            if (*setting->environment && text != setting->defaultValue && !text.empty() && !state().fromEnvironment[key])
            {
                putEnvironment(setting->environment, text.c_str());
                ++result.applied;
            }
        }
        return result;
    }

    const std::filesystem::path &path()
    {
        return state().path;
    }

    std::string value(const std::string &key)
    {
        if (!state().table)
            return {};
        const Setting *setting = findSetting(*state().table, key);
        if (!setting)
            return {};
        if (state().fromEnvironment[key])
            if (const char *environment = std::getenv(setting->environment))
                return environment;
        auto it = state().values.find(key);
        return it != state().values.end() && !it->second.empty() ? it->second : setting->defaultValue;
    }

    bool setValue(const std::string &key, const std::string &value)
    {
        if (!state().table || !findSetting(*state().table, key))
            return false;
        state().values[key] = value;
        return true;
    }

    bool overriddenByEnvironment(const std::string &key)
    {
        return state().fromEnvironment[key];
    }

    bool save()
    {
        if (!state().table)
            return false;
        const std::string text = renderText(*state().table, state().values);

        std::filesystem::path temporary = state().path;
        temporary += ".tmp";
        std::error_code error;
        {
            std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(text.data(), static_cast<std::streamsize>(text.size()));
            out.close();
            if (!out)
            {
                std::filesystem::remove(temporary, error);
                return false;
            }
        }
        std::filesystem::rename(temporary, state().path, error); // replaces the old file
        if (error)
        {
            std::filesystem::remove(temporary, error);
            return false;
        }
        return true;
    }
}
