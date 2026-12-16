#pragma once

// MKSM: the settings file's text format, generic: a game registers its table of settings (key "section.name", the
// environment variable it stands for, its default, a comment) and this reads and writes the file's text. No
// platform dependencies; shared with a game's launcher.

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace ps2_settings
{
    struct Setting
    {
        const char *key;          // section.name
        const char *environment;  // the variable it stands for; empty for a setting only a launcher reads
        const char *defaultValue; // the behavior with the variable unset
        const char *comment;
    };

    // A game's table and the first lines of its file (each ending in a newline).
    struct Table
    {
        const Setting *settings;
        size_t count;
        const char *header;
    };

    inline const Setting *findSetting(const Table &table, const std::string &key)
    {
        for (size_t i = 0; i < table.count; ++i)
            if (key == table.settings[i].key)
                return &table.settings[i];
        return nullptr;
    }

    inline std::string trimmed(const std::string &text)
    {
        const size_t first = text.find_first_not_of(" \t\r");
        if (first == std::string::npos)
            return {};
        return text.substr(first, text.find_last_not_of(" \t\r") - first + 1u);
    }

    // The values a file's text holds, by key ("display.aspect"); unknown keys are listed apart.
    struct Parsed
    {
        std::map<std::string, std::string> values;
        std::vector<std::string> unknown;
    };

    inline Parsed parseText(const Table &table, std::string content)
    {
        Parsed parsed;
        if (content.compare(0, 3, "\xEF\xBB\xBF") == 0)
            content.erase(0, 3);
        std::string section;
        for (size_t start = 0; start < content.size();)
        {
            size_t end = content.find('\n', start);
            if (end == std::string::npos)
                end = content.size();
            const std::string line = trimmed(content.substr(start, end - start));
            start = end + 1u;
            if (line.empty() || line[0] == '#' || line[0] == ';')
                continue;
            if (line.front() == '[' && line.back() == ']')
            {
                section = trimmed(line.substr(1, line.size() - 2u));
                continue;
            }
            const size_t equals = line.find('=');
            if (equals == std::string::npos)
                continue;
            const std::string key = section + "." + trimmed(line.substr(0, equals));
            if (!findSetting(table, key))
            {
                parsed.unknown.push_back(key);
                continue;
            }
            parsed.values[key] = trimmed(line.substr(equals + 1u));
        }
        return parsed;
    }

    // A value from the map, or the setting's default when it is missing or empty.
    inline std::string valueOrDefault(const std::map<std::string, std::string> &values, const Setting &setting)
    {
        auto it = values.find(setting.key);
        return it != values.end() && !it->second.empty() ? it->second : setting.defaultValue;
    }

    // The whole file's text, every setting with its comment, in the table's order.
    inline std::string renderText(const Table &table, const std::map<std::string, std::string> &values)
    {
        std::string text = table.header;
        std::string section;
        for (size_t i = 0; i < table.count; ++i)
        {
            const Setting &setting = table.settings[i];
            const std::string key = setting.key;
            const std::string thisSection = key.substr(0, key.find('.'));
            if (thisSection != section)
            {
                text += "\n[" + thisSection + "]\n";
                section = thisSection;
            }
            text += std::string("# ") + setting.comment;
            if (*setting.environment)
                text += std::string(" (") + setting.environment + ")";
            text += "\n" + key.substr(key.find('.') + 1u) + " = " + valueOrDefault(values, setting) + "\n";
        }
        return text;
    }
}
