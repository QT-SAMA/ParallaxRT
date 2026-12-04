#pragma once

#include <string>
#include <string_view>
#include <vector>

// Path helpers shared by the LAN streaming server and its web player.
//
// The browser served by ParallaxRT only knows about the roots the host hands
// out. Explorer happily shows SMB shares that were mapped with `net use`
// (E: -> \\server\share) and it also lets you type a UNC path directly, so the
// streaming server has to cope with both shapes:
//
//   C:\Users\Someone\Videos\Clip.mp4        local drive
//   E:\Videos\Clip.mp4                      mapped network drive (DRIVE_REMOTE)
//   \\192.168.1.2\share\Videos\Clip.mp4  UNC share, no drive letter
//
// Three things break a naive implementation, and this file addresses all of
// them:
//
//  1. Mapped drives report DRIVE_REMOTE from GetDriveType(), not DRIVE_FIXED.
//     Filtering for fixed drives hides every network mapping.
//  2. A process that runs with an elevated token does not share the DOS device
//     map of the interactive logon, so GetLogicalDrives() silently omits the
//     mapped letters. The mapping still exists under HKCU\Network, which is
//     readable from any token of the same user.
//  3. Path checks written for "X:\..." form reject or mis-parse "\\server\share".

namespace parallaxrt::paths {

enum class RootKind {
    Local,          // fixed or removable volume, addressed as "X:\"
    NetworkMapped,  // SMB mapping, addressed as "X:\" when present in this logon's device map
    NetworkUnc,     // SMB share addressed as "\\server\share" with no drive letter
};

// One entry of the file browser's root list.
struct BrowseRoot {
    std::wstring display;  // "C: (System)", "E:  \\192.168.1.2\videos"
    std::wstring path;     // "C:\" or "\\192.168.1.2\videos"; never has a trailing separator
    RootKind kind = RootKind::Local;
    std::wstring remote;   // "\\server\share" behind a mapped letter, empty otherwise

    bool isNetwork() const { return kind != RootKind::Local; }
};

// Lists the local volumes and SMB shares the browser should offer.
//
// Enumeration never touches the network: no GetFileAttributes(), no
// GetDiskFreeSpace(), no directory probes. A sleeping NAS would otherwise stall
// the HTTP request for tens of seconds while TCP timeouts expire. Callers that
// need liveness can stat a single share afterwards, on a worker thread.
std::vector<BrowseRoot> enumerateBrowseRoots();

// Adds a user-supplied "\\server\share" root, skipping duplicates.
// Returns false when |unc| is not a share-level UNC path.
bool addUncRoot(const std::wstring& unc, std::vector<BrowseRoot>& roots);

// Canonicalizes a path typed into the browser or sent by the player.
//
// Accepts forward slashes, surrounding quotes and whitespace, and the
// \\?\ and \\?\UNC\ extended-length prefixes. Rejects relative paths, drive
// relative paths ("C:foo") and the \\.\ device namespace. "." and ".." are
// resolved lexically and clamp at the root, so the result can never point
// above the root it was built from.
//
// Output form: "C:\", "C:\Videos", "\\server\share", "\\server\share\Videos".
bool normalizeUserPath(std::wstring_view input, std::wstring& normalized);

// True for "\\server\share..." paths (extended-length prefixes excluded).
bool isUncPath(const std::wstring& path);

// Parent of a normalized path, for the browser's "up" button.
// A drive root and a share root are their own parent: the browser must never
// climb to "C:" or to "\\server".
std::wstring parentPath(const std::wstring& path);

// True when |child| is |root| or lives below it. Comparison is case-insensitive
// and boundary aware, so "C:\Media2" is not inside "C:\Media".
bool isPathInside(const std::wstring& root, const std::wstring& child);

// Reads the UNC target of a mapped drive letter from HKCU\Network.
//
// Works even when the letter is absent from this process's DOS device map
// (elevated token, service account), which is exactly the case where
// WNetGetConnection() fails with ERROR_NOT_CONNECTED.
bool lookupMappedDriveTarget(wchar_t letter, std::wstring& unc);

// Best-effort reconnect of a share for the current user, without a credential
// prompt. Returns ERROR_SUCCESS when the share is already connected or could be
// connected with the logon's saved credentials; otherwise the Win32 error, so
// the player can show "the share needs credentials" instead of an empty folder.
unsigned long ensureShareConnected(const std::wstring& unc);

}  // namespace parallaxrt::paths
