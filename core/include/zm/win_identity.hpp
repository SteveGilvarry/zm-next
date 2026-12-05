#pragma once
// Windows counterpart of the POSIX uid check on the worker link. Windows has no
// uids; a process's identity is the user SID in its access token. AF_UNIX
// sockets there report the peer's process id (SIO_AF_UNIX_GETPEERPID), and that
// process's token gives its SID. SIDs are handled in string form ("S-1-5-...").
// Windows only; the POSIX build never includes this header.

#if defined(_WIN32)
#include <cstdint>
#include <string>

namespace zm {

// This process's user SID, or "" if it can't be read.
std::string own_sid();

// The user SID of the process on the other end of a connected AF_UNIX socket.
// False if Windows can't report the peer or its token can't be opened.
bool peer_sid(uintptr_t sock, std::string& sid);

// Accepts a SID string ("S-1-5-80-...") or an account name ("NT SERVICE\zm-api",
// "HOST\user", "user") and returns the SID string. On failure, err says why.
bool resolve_sid(const std::string& sid_or_account, std::string& sid, std::string& err);

} // namespace zm
#endif
