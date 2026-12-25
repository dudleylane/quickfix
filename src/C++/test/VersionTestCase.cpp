#include "catch_amalgamated.hpp"

#include <quickfix/QuickFIXVersion.h>

#include <string>

// QuickFIXVersion.h is generated from project() in the top-level CMakeLists.txt, which also sets the
// library's soname, and lives only in include/quickfix/. Including it as <quickfix/...> goes through
// the quickfix target's INTERFACE include directory, as an in-tree consumer's include would. The
// expected values come from the same project() call, and the library's name and numbers from the
// quickfix target, as compile definitions on ut.

TEST_CASE("VersionTestCase")
{
    const int majorVersion = QUICKFIX_EXPECTED_VERSION_MAJOR;
    const int minorVersion = QUICKFIX_EXPECTED_VERSION_MINOR;
    const int patchVersion = QUICKFIX_EXPECTED_VERSION_PATCH;
    const std::string version =
        std::to_string(majorVersion) + "." + std::to_string(minorVersion) + "." + std::to_string(patchVersion);

    SECTION("headerMatchesProjectVersion")
    {
        CHECK(std::string(QUICKFIX_FORK) == "dudleylane-quickfix");
        CHECK(std::string(QUICKFIX_VERSION) == version);
        CHECK(DUDLEYLANE_QUICKFIX_VERSION == majorVersion * 10000 + minorVersion * 100 + patchVersion);
    }

    // Builds from before the releases were numbered from 1 have a number in it, up to 23. If this were one
    // too, they would pass a check written for a newer release (#330).
    SECTION("theOldMajorCannotBeCompared")
    {
        CHECK(std::string(QUICKFIX_VERSION_MAJOR).find("DUDLEYLANE_QUICKFIX_VERSION") != std::string::npos);
    }

    // Upstream's library is libquickfix, and this one was until #330. Under a name of its own it can have the
    // release's number, and no program built for the one can load the other (#51).
    SECTION("libraryHasItsOwnNameAndTheReleasesNumber")
    {
        CHECK(std::string(QUICKFIX_LIBRARY_NAME) == "dudleylane-quickfix");
        CHECK(std::string(QUICKFIX_LIBRARY_VERSION) == version);
        CHECK(std::string(QUICKFIX_LIBRARY_SOVERSION) == std::to_string(majorVersion));
    }
}
