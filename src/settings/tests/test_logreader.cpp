// Reading shell.log for the Diagnostics list on Home (LogReader.h).

#include "doctest.h"

#include "LogReader.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

std::string utf16le(const std::string &ascii)
{
    std::string out;
    for (char c : ascii) {
        out.push_back(c);
        out.push_back('\0');
    }
    return out;
}

fs::path writeTemp(const char *name, const std::string &bytes)
{
    wchar_t dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, dir);
    auto p = fs::path(dir) / name;
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(bytes.data(), std::streamsize(bytes.size()));
    return p;
}

const char *kLines =
    "Nilesoft Shell\r\n"
    "2026-11-29 20:34:58 [info] Register completed successfully.\r\n"
    "2026-11-29 20:35:02 [warning] Something to look at.\r\n";

} // namespace

TEST_CASE("log reader: UTF-16LE with a BOM, as shell.dll creates it")
{
    auto p = writeTemp("nsp-test-log-bom.log", std::string("\xFF\xFE", 2) + utf16le(kLines));
    auto e = logreader::readTail(p);
    REQUIRE(e.size() == 2);
    CHECK(e[0].level == "warning"); // newest first
    CHECK(e[1].message == "Register completed successfully.");
    fs::remove(p);
}

TEST_CASE("log reader: UTF-16LE without a BOM, after Clear log in 2.3.3 emptied the file")
{
    // shell.dll writes the BOM only into a file it creates, so it appended to the
    // empty file without one.
    auto p = writeTemp("nsp-test-log-nobom.log", utf16le(std::string("\r\n") + kLines));
    auto e = logreader::readTail(p);
    REQUIRE(e.size() == 2);
    CHECK(e[1].time == "2026-11-29 20:34:58");
    CHECK(e[1].message == "Register completed successfully.");

    // Read from the middle: the cut first line is dropped, the rest stays aligned.
    std::string big;
    for (int i = 0; i < 200; ++i)
        big += "2026-11-29 20:34:58 [info] Line number " + std::to_string(i) + ".\r\n";
    auto q = writeTemp("nsp-test-log-nobom-big.log", utf16le(big));
    auto tail = logreader::readTail(q, 5, 1001);
    REQUIRE(tail.size() == 5);
    CHECK(tail[0].message == "Line number 199.");
    fs::remove(p);
    fs::remove(q);
}

TEST_CASE("log reader: UTF-8 is still read as UTF-8")
{
    auto p = writeTemp("nsp-test-log-utf8.log", std::string("\xEF\xBB\xBF") + kLines + "2026-11-29 20:36:00 [error] Fehler \xC3\xA4\r\n");
    auto e = logreader::readTail(p);
    REQUIRE(e.size() == 3);
    CHECK(e[0].message == "Fehler \xC3\xA4");
    fs::remove(p);
}
