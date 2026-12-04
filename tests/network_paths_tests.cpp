// Standalone checks for src/core/network_paths.cpp.
//
// Build:  cmake --preset ... -DPARALLAXRT_BUILD_TESTS=ON
//         cmake --build ... --target parallaxrt_paths_tests
// Run:    ctest --test-dir <build dir> -R network_paths --output-on-failure
//
// The suite deliberately avoids a test framework: the project has no third
// party test dependency, and these are plain string checks plus one read-only
// enumeration of the host.

#include "core/network_paths.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void ReportFailure(int line, const char* expression) {
    std::printf("FAIL (line %d): %s\n", line, expression);
    ++g_failures;
}

void CheckTrue(bool condition, int line, const char* expression) {
    if (!condition) {
        ReportFailure(line, expression);
    }
}

void CheckNormalized(const wchar_t* input, const wchar_t* expected, int line) {
    std::wstring actual;
    if (!parallaxrt::paths::normalizeUserPath(input, actual)) {
        std::printf("FAIL (line %d): normalizeUserPath(\"%ls\") was rejected, expected \"%ls\"\n", line, input,
                    expected);
        ++g_failures;
        return;
    }
    if (actual != expected) {
        std::printf("FAIL (line %d): normalizeUserPath(\"%ls\") = \"%ls\", expected \"%ls\"\n", line, input,
                    actual.c_str(), expected);
        ++g_failures;
    }
}

void CheckRejected(const wchar_t* input, int line) {
    std::wstring actual;
    if (parallaxrt::paths::normalizeUserPath(input, actual)) {
        std::printf("FAIL (line %d): normalizeUserPath(\"%ls\") = \"%ls\", expected rejection\n", line, input,
                    actual.c_str());
        ++g_failures;
    }
}

void CheckWide(const std::wstring& actual, const wchar_t* expected, int line, const char* call) {
    if (actual != expected) {
        std::printf("FAIL (line %d): %s = \"%ls\", expected \"%ls\"\n", line, call, actual.c_str(), expected);
        ++g_failures;
    }
}

#define CHECK(expr) CheckTrue((expr), __LINE__, #expr)
#define CHECK_NORMALIZED(input, expected) CheckNormalized((input), (expected), __LINE__)
#define CHECK_REJECTED(input) CheckRejected((input), __LINE__)
#define CHECK_WIDE(actual, expected) CheckWide((actual), (expected), __LINE__, #actual)

void TestNormalization() {
    CHECK_NORMALIZED(L"C:", L"C:\\");
    CHECK_NORMALIZED(L"c:\\Videos\\", L"C:\\Videos");
    CHECK_NORMALIZED(L"  \"D:\\XXX\\Clip.mp4\"  ", L"D:\\XXX\\Clip.mp4");
    CHECK_NORMALIZED(L"D:/XXX//Clip.mp4", L"D:\\XXX\\Clip.mp4");
    CHECK_NORMALIZED(L"\\\\192.168.1.2\\xxx\\", L"\\\\192.168.1.2\\xxx");
    CHECK_NORMALIZED(L"\\\\192.168.1.2\\xxx\\videos\\film.mp4", L"\\\\192.168.1.2\\xxx\\videos\\film.mp4");
    CHECK_NORMALIZED(L"\\\\192.168.1.2\\xxx\\a\\..\\b", L"\\\\192.168.1.2\\xxx\\b");
    CHECK_NORMALIZED(L"\\\\192.168.1.2\\xxx\\..\\..", L"\\\\192.168.1.2\\xxx");
    CHECK_NORMALIZED(L"\\\\?\\UNC\\server\\share\\videos", L"\\\\server\\share\\videos");
    CHECK_NORMALIZED(L"\\\\?\\C:\\Videos", L"C:\\Videos");
    CHECK_NORMALIZED(L"C:\\a\\..\\..\\b", L"C:\\b");
    CHECK_NORMALIZED(L"C:\\a\\.\\b", L"C:\\a\\b");
}

void TestRejections() {
    CHECK_REJECTED(L"");
    CHECK_REJECTED(L"   ");
    CHECK_REJECTED(L"videos\\film.mp4");
    CHECK_REJECTED(L"C:foo");
    CHECK_REJECTED(L"\\rooted-on-current-drive");
    CHECK_REJECTED(L"\\\\.\\pipe\\parallaxrt");
    CHECK_REJECTED(L"\\\\server");
    CHECK_REJECTED(L"\\\\server\\\\");
    CHECK_REJECTED(L"\\\\?\\Volume{1234}\\videos");
}

void TestParent() {
    CHECK_WIDE(parallaxrt::paths::parentPath(L"C:\\"), L"C:\\");
    CHECK_WIDE(parallaxrt::paths::parentPath(L"C:\\Videos"), L"C:\\");
    CHECK_WIDE(parallaxrt::paths::parentPath(L"C:\\Videos\\Sub"), L"C:\\Videos");
    CHECK_WIDE(parallaxrt::paths::parentPath(L"\\\\server\\share"), L"\\\\server\\share");
    CHECK_WIDE(parallaxrt::paths::parentPath(L"\\\\server\\share\\Videos"), L"\\\\server\\share");
    CHECK_WIDE(parallaxrt::paths::parentPath(L"\\\\server\\share\\Videos\\Sub"), L"\\\\server\\share\\Videos");
}

void TestContainment() {
    CHECK(parallaxrt::paths::isPathInside(L"C:\\", L"C:\\Videos"));
    CHECK(parallaxrt::paths::isPathInside(L"C:\\Videos", L"C:\\Videos"));
    CHECK(!parallaxrt::paths::isPathInside(L"C:\\Videos", L"C:\\Videos2\\clip.mp4"));
    CHECK(parallaxrt::paths::isPathInside(L"C:\\Videos", L"C:\\Videos\\clip.mp4"));
    CHECK(parallaxrt::paths::isPathInside(L"c:\\videos", L"C:\\Videos\\Clip.mp4"));
    CHECK(!parallaxrt::paths::isPathInside(L"C:\\", L"\\\\server\\share\\clip.mp4"));
    CHECK(parallaxrt::paths::isPathInside(L"\\\\server\\share", L"\\\\server\\share\\Videos"));
    CHECK(!parallaxrt::paths::isPathInside(L"\\\\server\\share", L"\\\\server\\share2\\Videos"));
    CHECK(!parallaxrt::paths::isPathInside(L"\\\\server\\share\\Videos", L"\\\\server\\share"));
    CHECK(!parallaxrt::paths::isPathInside(L"C:\\Videos", L"C:\\Videos\\..\\Windows"));
}

void TestUncRoots() {
    std::vector<parallaxrt::paths::BrowseRoot> roots;
    CHECK(parallaxrt::paths::addUncRoot(L"\\\\192.168.1.2\\xxx", roots));
    CHECK(roots.size() == 1);
    CHECK(roots.front().isNetwork());
    CHECK_WIDE(roots.front().path, L"\\\\192.168.1.2\\xxx");
    CHECK(parallaxrt::paths::addUncRoot(L"\\\\192.168.1.2\\XXX\\", roots));
    CHECK(roots.size() == 1);
    CHECK(!parallaxrt::paths::addUncRoot(L"\\\\192.168.1.2\\xxx\\videos", roots));
    CHECK(!parallaxrt::paths::addUncRoot(L"C:\\Videos", roots));
    CHECK(parallaxrt::paths::addUncRoot(L"\\\\nas\\media", roots));
    CHECK(roots.size() == 2);
}

void TestHostEnumeration() {
    const std::vector<parallaxrt::paths::BrowseRoot> roots = parallaxrt::paths::enumerateBrowseRoots();
    CHECK(!roots.empty());
    if (roots.empty()) {
        return;
    }

    int localCount = 0;
    int networkCount = 0;
    for (const parallaxrt::paths::BrowseRoot& root : roots) {
        std::wstring normalized;
        CHECK(parallaxrt::paths::normalizeUserPath(root.path, normalized));
        CHECK_WIDE(normalized, root.path.c_str());
        CHECK(!root.display.empty());
        if (root.isNetwork()) {
            ++networkCount;
            CHECK(parallaxrt::paths::isUncPath(root.remote));
            CHECK(parallaxrt::paths::normalizeUserPath(root.remote, normalized));
            CHECK_WIDE(normalized, root.remote.c_str());
        } else {
            ++localCount;
        }
        std::printf("root: kind=%s path=\"%ls\" display=\"%ls\"\n", root.isNetwork() ? "network" : "local",
                    root.path.c_str(), root.display.c_str());
    }
    std::printf("roots: %d local, %d network\n", localCount, networkCount);
    CHECK(localCount >= 1);

    // Informational: a mapped letter must stay resolvable through the per-user
    // mapping list even when the caller cannot use the drive letter itself.
    std::wstring mapped;
    if (parallaxrt::paths::lookupMappedDriveTarget(L'E', mapped)) {
        std::printf("E: resolves to \"%ls\"\n", mapped.c_str());
    }
}

}  // namespace

int main() {
    std::printf("network_paths tests\n");
    TestNormalization();
    TestRejections();
    TestParent();
    TestContainment();
    TestUncRoots();
    TestHostEnumeration();

    if (g_failures == 0) {
        std::printf("all checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
}
