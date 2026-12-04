#include "core/network_paths.h"

#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <vector>

#include <windows.h>
// WNetGetConnectionW / WNetAddConnection2W. mpr.h no longer ships with recent
// Windows SDKs; the declarations live in winnetwk.h and the import library is
// still mpr.lib.
#include <winnetwk.h>

namespace parallaxrt::paths {
namespace {

constexpr wchar_t kSep = L'\\';

bool IsBlank(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
}

std::wstring TrimInput(std::wstring_view input) {
    size_t first = 0;
    size_t last = input.size();
    while (first < last && (IsBlank(input[first]) || input[first] == L'"')) {
        ++first;
    }
    while (last > first && (IsBlank(input[last - 1]) || input[last - 1] == L'"')) {
        --last;
    }
    return std::wstring(input.substr(first, last - first));
}

// Splits the part below a root into components, dropping "." and resolving ".."
// lexically. ".." at the top of the list is ignored, so the result can never
// climb above the root the caller handed in.
void ResolveComponents(const std::wstring& tail, std::vector<std::wstring>& out) {
    out.clear();
    size_t pos = 0;
    while (pos <= tail.size()) {
        size_t sep = tail.find(kSep, pos);
        if (sep == std::wstring::npos) {
            sep = tail.size();
        }
        const std::wstring part = tail.substr(pos, sep - pos);
        if (part.empty() || part == L".") {
            // Nothing to do: empty components come from duplicate separators.
        } else if (part == L"..") {
            if (!out.empty()) {
                out.pop_back();
            }
        } else {
            out.push_back(part);
        }
        if (sep == tail.size()) {
            break;
        }
        pos = sep + 1;
    }
}

bool IsValidShareComponent(const std::wstring& part) {
    if (part.empty()) {
        return false;
    }
    for (const wchar_t c : part) {
        if (c < 0x20 || c == L':' || c == L'*' || c == L'?' || c == L'"' ||
            c == L'<' || c == L'>' || c == L'|') {
            return false;
        }
    }
    return true;
}

// Index just past "\\server\share" in a normalized UNC path.
size_t UncShareLength(const std::wstring& path) {
    const size_t serverSep = path.find(kSep, 2);
    if (serverSep == std::wstring::npos) {
        return path.size();
    }
    const size_t shareSep = path.find(kSep, serverSep + 1);
    return (shareSep == std::wstring::npos) ? path.size() : shareSep;
}

int CompareNoCase(const std::wstring& a, const std::wstring& b, size_t count) {
    return _wcsnicmp(a.c_str(), b.c_str(), count);
}

bool EqualsNoCase(const std::wstring& a, const std::wstring& b) {
    return a.size() == b.size() && CompareNoCase(a, b, a.size()) == 0;
}

std::wstring ReadStringValue(HKEY key, const wchar_t* name) {
    DWORD type = 0;
    DWORD bytes = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS) {
        return {};
    }
    if (type != REG_SZ && type != REG_EXPAND_SZ) {
        return {};
    }
    std::wstring buffer(bytes / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(buffer.data()), &bytes) !=
        ERROR_SUCCESS) {
        return {};
    }
    buffer.resize(wcslen(buffer.c_str()));
    if (type == REG_EXPAND_SZ && !buffer.empty()) {
        const DWORD needed = ExpandEnvironmentStringsW(buffer.c_str(), nullptr, 0);
        if (needed > 1) {
            std::wstring expanded(needed, L'\0');
            const DWORD written = ExpandEnvironmentStringsW(buffer.c_str(), expanded.data(), needed);
            if (written > 0 && written <= needed) {
                expanded.resize(written - 1);
                buffer.swap(expanded);
            }
        }
    }
    return buffer;
}

bool QueryDeviceMapTarget(wchar_t letter, std::wstring& unc) {
    const wchar_t local[3] = {letter, L':', L'\0'};
    DWORD size = 0;
    DWORD status = WNetGetConnectionW(local, nullptr, &size);
    if (status != ERROR_MORE_DATA && status != ERROR_SUCCESS) {
        return false;
    }
    std::wstring buffer(size + 1, L'\0');
    size = static_cast<DWORD>(buffer.size());
    status = WNetGetConnectionW(local, buffer.data(), &size);
    if (status != ERROR_SUCCESS) {
        return false;
    }
    buffer.resize(wcslen(buffer.c_str()));
    std::wstring normalized;
    if (!normalizeUserPath(buffer, normalized) || !isUncPath(normalized)) {
        return false;
    }
    unc.swap(normalized);
    return true;
}

std::wstring VolumeLabel(const std::wstring& root) {
    wchar_t label[MAX_PATH + 1] = {};
    if (GetVolumeInformationW(root.c_str(), label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0)) {
        return label;
    }
    return {};
}

BrowseRoot MakeLocalRoot(wchar_t letter, const std::wstring& root, RootKind kind) {
    BrowseRoot entry;
    entry.path = root;
    entry.kind = kind;
    entry.display = std::wstring(1, letter) + L":";
    const std::wstring label = VolumeLabel(root);
    if (!label.empty()) {
        entry.display += L" (" + label + L")";
    }
    return entry;
}

}  // namespace

bool normalizeUserPath(std::wstring_view input, std::wstring& normalized) {
    std::wstring text = TrimInput(input);
    if (text.empty()) {
        return false;
    }
    for (const wchar_t c : text) {
        if (c < 0x20) {
            return false;
        }
    }
    for (wchar_t& c : text) {
        if (c == L'/') {
            c = kSep;
        }
    }

    if (text.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        text = L"\\\\" + text.substr(8);
    } else if (text.rfind(L"\\\\?\\", 0) == 0) {
        text = text.substr(4);
    } else if (text.rfind(L"\\\\.\\", 0) == 0) {
        return false;  // device namespace, never a browsable folder
    }

    const bool unc = text.size() >= 2 && text[0] == kSep && text[1] == kSep;
    std::wstring collapsed;
    collapsed.reserve(text.size());
    size_t start = 0;
    if (unc) {
        collapsed.assign(2, kSep);
        start = 2;
    } else if (!text.empty() && text[0] == kSep) {
        return false;  // root relative path on the current drive
    }

    bool previousWasSeparator = true;  // hides duplicate separators right after the root
    for (size_t i = start; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == kSep) {
            if (previousWasSeparator) {
                continue;
            }
            previousWasSeparator = true;
            collapsed.push_back(c);
        } else {
            previousWasSeparator = false;
            collapsed.push_back(c);
        }
    }

    if (unc) {
        const size_t serverSep = collapsed.find(kSep, 2);
        if (serverSep == std::wstring::npos) {
            return false;
        }
        std::wstring server = collapsed.substr(2, serverSep - 2);
        const size_t shareSep = collapsed.find(kSep, serverSep + 1);
        std::wstring share = (shareSep == std::wstring::npos)
                                 ? collapsed.substr(serverSep + 1)
                                 : collapsed.substr(serverSep + 1, shareSep - serverSep - 1);
        if (!IsValidShareComponent(server) || !IsValidShareComponent(share)) {
            return false;
        }
        std::vector<std::wstring> components;
        if (shareSep != std::wstring::npos) {
            ResolveComponents(collapsed.substr(shareSep + 1), components);
        }
        std::wstring out = L"\\\\" + server + L"\\" + share;
        for (const std::wstring& component : components) {
            out += kSep;
            out += component;
        }
        normalized.swap(out);
        return true;
    }

    if (collapsed.size() < 2 || !iswalpha(collapsed[0]) || collapsed[1] != L':') {
        return false;  // relative path
    }
    const wchar_t letter = static_cast<wchar_t>(std::towupper(static_cast<std::wint_t>(collapsed[0])));
    const std::wstring tail = collapsed.substr(2);
    if (!tail.empty() && tail[0] != kSep) {
        return false;  // drive relative path such as "C:foo"
    }
    std::vector<std::wstring> components;
    ResolveComponents(tail, components);

    std::wstring out;
    out.push_back(letter);
    out += L":\\";
    for (size_t i = 0; i < components.size(); ++i) {
        if (i > 0) {
            out += kSep;
        }
        out += components[i];
    }
    normalized.swap(out);
    return true;
}

bool isUncPath(const std::wstring& path) {
    if (path.size() < 3 || path[0] != kSep || path[1] != kSep) {
        return false;
    }
    if (path[2] == L'?' || path[2] == L'.') {
        return false;
    }
    return true;
}

std::wstring parentPath(const std::wstring& path) {
    std::wstring normalized;
    if (!normalizeUserPath(path, normalized)) {
        return {};
    }
    if (!isUncPath(normalized)) {
        if (normalized.size() <= 3) {
            return normalized;  // "C:\" is its own parent
        }
        const size_t separator = normalized.find_last_of(kSep);
        if (separator == std::wstring::npos) {
            return normalized;
        }
        std::wstring parent = normalized.substr(0, separator);
        if (parent.size() == 2) {
            parent += kSep;  // keep "C:\" shape
        }
        return parent;
    }

    // A share root is its own parent: never hand out "\\server".
    const size_t shareEnd = UncShareLength(normalized);
    if (shareEnd >= normalized.size()) {
        return normalized;
    }
    const size_t separator = normalized.find_last_of(kSep);
    if (separator == std::wstring::npos || separator < shareEnd) {
        return normalized.substr(0, shareEnd);
    }
    return normalized.substr(0, separator);
}

bool isPathInside(const std::wstring& root, const std::wstring& child) {
    std::wstring normalizedRoot;
    std::wstring normalizedChild;
    if (!normalizeUserPath(root, normalizedRoot) || !normalizeUserPath(child, normalizedChild)) {
        return false;
    }
    if (normalizedRoot.size() > normalizedChild.size()) {
        return false;
    }
    if (CompareNoCase(normalizedRoot, normalizedChild, normalizedRoot.size()) != 0) {
        return false;
    }
    if (normalizedRoot.size() == normalizedChild.size()) {
        return true;
    }
    if (normalizedRoot.back() == kSep) {
        return true;  // "C:\" prefix already ends on a boundary
    }
    return normalizedChild[normalizedRoot.size()] == kSep;
}

bool lookupMappedDriveTarget(wchar_t letter, std::wstring& unc) {
    if (!iswalpha(letter)) {
        return false;
    }
    const wchar_t upper = static_cast<wchar_t>(std::towupper(static_cast<std::wint_t>(letter)));
    const wchar_t* const subKeys[] = {
        L"Network\\%c",
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Network\\%c",
    };
    for (const wchar_t* pattern : subKeys) {
        wchar_t subKey[128] = {};
        if (swprintf_s(subKey, pattern, upper) < 1) {
            continue;
        }
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, subKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
            continue;
        }
        const std::wstring value = ReadStringValue(key, L"RemotePath");
        RegCloseKey(key);
        std::wstring normalized;
        if (!value.empty() && normalizeUserPath(value, normalized) && isUncPath(normalized)) {
            unc.swap(normalized);
            return true;
        }
    }
    return false;
}

std::vector<BrowseRoot> enumerateBrowseRoots() {
    std::vector<BrowseRoot> roots;
    bool present[26] = {};

    const DWORD mask = GetLogicalDrives();
    for (int index = 0; index < 26; ++index) {
        if ((mask & (1UL << index)) == 0) {
            continue;
        }
        const wchar_t letter = static_cast<wchar_t>(L'A' + index);
        const std::wstring root = std::wstring(1, letter) + L":\\";
        const UINT type = GetDriveTypeW(root.c_str());

        BrowseRoot entry;
        if (type == DRIVE_REMOTE) {
            entry.path = root;
            entry.kind = RootKind::NetworkMapped;
            entry.display = std::wstring(1, letter) + L":";
            if (!lookupMappedDriveTarget(letter, entry.remote)) {
                QueryDeviceMapTarget(letter, entry.remote);
            }
            if (!entry.remote.empty()) {
                entry.display += L"  " + entry.remote;
            }
        } else if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_RAMDISK) {
            entry = MakeLocalRoot(letter, root, RootKind::Local);
        } else {
            continue;  // no media, CD-ROM tray, unknown virtual device
        }
        present[index] = true;
        roots.push_back(std::move(entry));
    }

    // Mappings that exist for this user but are missing from the calling
    // process's device map (elevated token, service account). They are only
    // reachable through the UNC target, so expose the share path itself.
    HKEY networkKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Network", 0, KEY_READ, &networkKey) == ERROR_SUCCESS) {
        for (DWORD index = 0;; ++index) {
            wchar_t name[64] = {};
            DWORD nameLength = static_cast<DWORD>(std::size(name));
            const LSTATUS status = RegEnumKeyExW(networkKey, index, name, &nameLength, nullptr, nullptr, nullptr, nullptr);
            if (status == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (status != ERROR_SUCCESS) {
                continue;
            }
            if (nameLength != 1 || !iswalpha(name[0])) {
                continue;
            }
            const int slot = static_cast<int>(std::towupper(static_cast<std::wint_t>(name[0]))) - L'A';
            if (slot < 0 || slot >= 26 || present[slot]) {
                continue;
            }
            std::wstring target;
            if (!lookupMappedDriveTarget(name[0], target)) {
                continue;
            }
            BrowseRoot entry;
            entry.path = target;
            entry.remote = target;
            entry.kind = RootKind::NetworkMapped;
            entry.display = std::wstring(1, name[0]) + L":  " + target;
            present[slot] = true;
            roots.push_back(std::move(entry));
        }
        RegCloseKey(networkKey);
    }
    return roots;
}

bool addUncRoot(const std::wstring& unc, std::vector<BrowseRoot>& roots) {
    std::wstring normalized;
    if (!normalizeUserPath(unc, normalized) || !isUncPath(normalized)) {
        return false;
    }
    if (UncShareLength(normalized) != normalized.size()) {
        return false;  // must be the share root, not a folder below it
    }
    for (const BrowseRoot& existing : roots) {
        if (EqualsNoCase(existing.path, normalized)) {
            return true;
        }
    }
    BrowseRoot entry;
    entry.path = normalized;
    entry.remote = normalized;
    entry.kind = RootKind::NetworkUnc;
    entry.display = normalized;
    roots.push_back(std::move(entry));
    return true;
}

unsigned long ensureShareConnected(const std::wstring& unc) {
    std::wstring normalized;
    if (!normalizeUserPath(unc, normalized) || !isUncPath(normalized)) {
        return ERROR_INVALID_PARAMETER;
    }
    NETRESOURCEW resource{};
    resource.dwType = RESOURCETYPE_DISK;
    resource.lpRemoteName = const_cast<LPWSTR>(normalized.c_str());
    const DWORD status = WNetAddConnection2W(&resource, nullptr, nullptr, CONNECT_TEMPORARY);
    if (status == NO_ERROR || status == ERROR_ALREADY_ASSIGNED) {
        return ERROR_SUCCESS;
    }
    return status;
}

}  // namespace parallaxrt::paths
