// MKSM: the generic settings file (runtime/ps2_settings_ini.h, ps2_settings.h)
#include "MiniTest.h"
#include "runtime/ps2_settings.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace
{
    constexpr ps2_settings::Setting kTestSettings[] = {
        {"display.aspect", "PS2X_TEST_SETTINGS_ASPECT", "4:3", "the aspect"},
        {"display.filter", "PS2X_TEST_SETTINGS_FILTER", "bilinear", "the filter"},
        {"game.language", "", "en", "the language, a setting no variable stands for"},
    };
    constexpr char kTestHeader[] = "# test header\n";
    constexpr ps2_settings::Table kTestTable = {kTestSettings, 3u, kTestHeader};

    std::string readAll(const std::filesystem::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    void writeAll(const std::filesystem::path &path, const std::string &text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    void clearVariables()
    {
#ifdef _WIN32
        _putenv_s("PS2X_TEST_SETTINGS_ASPECT", "");
        _putenv_s("PS2X_TEST_SETTINGS_FILTER", "");
#else
        unsetenv("PS2X_TEST_SETTINGS_ASPECT");
        unsetenv("PS2X_TEST_SETTINGS_FILTER");
#endif
    }
}

void register_ps2_settings_tests()
{
    MiniTest::Case("Settings", [](TestCase &tc)
    {
        tc.Run("the text format: header, sections, comments, a BOM, unknown keys", [](TestCase &t)
        {
            const std::string text = ps2_settings::renderText(kTestTable, {{"display.aspect", "16:9"}, {"nothing.here", "x"}});
            t.IsTrue(text.rfind("# test header\n\n[display]\n# the aspect (PS2X_TEST_SETTINGS_ASPECT)\naspect = 16:9\n", 0) == 0,
                     "the header, the section, the comment with its variable, the value");
            t.IsTrue(text.find("filter = bilinear\n") != std::string::npos, "a missing value is the default");
            t.IsTrue(text.find("# the language, a setting no variable stands for\nlanguage = en\n") != std::string::npos,
                     "a setting without a variable has no variable in its comment");
            t.IsTrue(text.find("nothing.here") == std::string::npos, "an unknown value is not written");

            const ps2_settings::Parsed parsed =
                ps2_settings::parseText(kTestTable, "\xEF\xBB\xBF# c\n[display]\naspect = 21:9\nbogus=1\n[game]\nlanguage=\n");
            t.Equals(parsed.values.at("display.aspect"), std::string("21:9"), "the value after a BOM");
            t.Equals(parsed.unknown.size(), static_cast<size_t>(1), "one unknown key");
            t.Equals(parsed.unknown[0], std::string("display.bogus"), "named with its section");
            t.Equals(ps2_settings::valueOrDefault(parsed.values, kTestSettings[2]), std::string("en"),
                     "an empty value is the default");
            const ps2_settings::Parsed again = ps2_settings::parseText(kTestTable, text);
            t.IsTrue(again.unknown.empty() && again.values.at("display.aspect") == "16:9", "a round trip");
        });

        tc.Run("load: the file sets the variables, the environment wins, save writes the file", [](TestCase &t)
        {
            clearVariables();
            const std::filesystem::path dir = std::filesystem::temp_directory_path() / "ps2x_settings_test";
            std::filesystem::create_directories(dir);
            const std::filesystem::path file = dir / "settings.ini";
            writeAll(file, "[display]\naspect = 16:9\nfilter = nearest\nzzz = 1\n[game]\nlanguage = fr\n");
            ps2_settings::putEnvironment("PS2X_TEST_SETTINGS_FILTER", "bilinear");

            const ps2_settings::LoadResult result = ps2_settings::load(kTestTable, file);
            t.IsTrue(result.fileFound, "the file was found");
            t.Equals(result.applied, 1u, "one variable set from the file (the aspect; the filter's was set already)");
            t.Equals(result.unknown.size(), static_cast<size_t>(1), "one unknown key");
            const char *aspect = std::getenv("PS2X_TEST_SETTINGS_ASPECT");
            t.IsTrue(aspect != nullptr && std::string(aspect) == "16:9", "the variable of the aspect");
            t.Equals(ps2_settings::value("display.aspect"), std::string("16:9"), "the value from the file");
            t.Equals(ps2_settings::value("display.filter"), std::string("bilinear"), "the environment wins");
            t.IsTrue(ps2_settings::overriddenByEnvironment("display.filter"), "overridden by the environment");
            t.IsTrue(!ps2_settings::overriddenByEnvironment("display.aspect"), "not overridden");
            t.Equals(ps2_settings::value("game.language"), std::string("fr"), "a setting without a variable");
            t.Equals(ps2_settings::value("nothing.here"), std::string(), "an unknown key is empty");

            t.IsTrue(ps2_settings::setValue("game.language", "de"), "setValue");
            t.IsTrue(!ps2_settings::setValue("nothing.here", "x"), "setValue refuses an unknown key");
            t.IsTrue(ps2_settings::save(), "save");
            const ps2_settings::Parsed saved = ps2_settings::parseText(kTestTable, readAll(file));
            t.Equals(saved.values.at("game.language"), std::string("de"), "the saved file holds the change");
            t.Equals(saved.values.at("display.filter"), std::string("nearest"), "the file's value, not the environment's");
            t.IsTrue(!std::filesystem::exists(dir / "settings.ini.tmp"), "no temporary file is left");
            t.Equals(readAll(file), ps2_settings::renderText(kTestTable, saved.values), "the file is the rendered text");

            std::error_code error;
            std::filesystem::remove_all(dir, error);
            clearVariables();
        });

        tc.Run("load: no file is fine, a file that cannot be written reports it", [](TestCase &t)
        {
            clearVariables();
            const std::filesystem::path dir = std::filesystem::temp_directory_path() / "ps2x_settings_test_missing";
            const ps2_settings::LoadResult result = ps2_settings::load(kTestTable, dir / "settings.ini");
            t.IsTrue(!result.fileFound && result.applied == 0u, "no file: nothing found, nothing set");
            t.Equals(ps2_settings::value("display.aspect"), std::string("4:3"), "the default");
            t.IsTrue(!ps2_settings::save(), "the folder does not exist: save reports failure");
            std::filesystem::create_directories(dir);
            t.IsTrue(ps2_settings::save(), "save makes the file once the folder is there");
            std::error_code error;
            std::filesystem::remove_all(dir, error);
        });
    });
}
