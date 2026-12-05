// Windows peer identity for the worker link; see zm/win_identity.hpp.
#if defined(_WIN32)
#include "zm/net_compat.hpp"   // winsock2 before windows.h
#include "zm/win_identity.hpp"

#include <afunix.h>
#include <sddl.h>
#include <vector>

namespace zm {
namespace {

// The user SID string from a process's access token.
std::string token_sid(HANDLE process) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return {};
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    std::vector<unsigned char> buf(len);
    std::string out;
    if (len && GetTokenInformation(token, TokenUser, buf.data(), len, &len)) {
        char* s = nullptr;
        if (ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &s)) {
            out = s;
            LocalFree(s);
        }
    }
    CloseHandle(token);
    return out;
}

} // namespace

std::string own_sid() {
    static const std::string sid = token_sid(GetCurrentProcess());
    return sid;
}

bool peer_sid(uintptr_t sock, std::string& sid) {
    ULONG pid = 0;
    DWORD got = 0;
    if (WSAIoctl(static_cast<SOCKET>(sock), SIO_AF_UNIX_GETPEERPID, nullptr, 0, &pid,
                 sizeof(pid), &got, nullptr, nullptr) != 0 || pid == 0)
        return false;
    // The peer is still connected, so its pid can't have been reused yet.
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    sid = token_sid(proc);
    CloseHandle(proc);
    return !sid.empty();
}

bool resolve_sid(const std::string& in, std::string& sid, std::string& err) {
    PSID psid = nullptr;
    if (in.rfind("S-1-", 0) == 0 || in.rfind("s-1-", 0) == 0) {
        if (!ConvertStringSidToSidA(in.c_str(), &psid)) {
            err = "not a valid SID";
            return false;
        }
        char* s = nullptr;
        const bool ok = ConvertSidToStringSidA(psid, &s);   // normalise case/format
        if (ok) { sid = s; LocalFree(s); }
        LocalFree(psid);
        if (!ok) err = "not a valid SID";
        return ok;
    }
    DWORD sidLen = 0, domLen = 0;
    SID_NAME_USE use;
    LookupAccountNameA(nullptr, in.c_str(), nullptr, &sidLen, nullptr, &domLen, &use);
    if (!sidLen) {
        err = "no such account (" + zm_strerror(static_cast<int>(GetLastError())) + ")";
        return false;
    }
    std::vector<unsigned char> sidBuf(sidLen);
    std::vector<char> dom(domLen ? domLen : 1);
    if (!LookupAccountNameA(nullptr, in.c_str(), sidBuf.data(), &sidLen, dom.data(), &domLen,
                            &use)) {
        err = "account lookup failed (" + zm_strerror(static_cast<int>(GetLastError())) + ")";
        return false;
    }
    char* s = nullptr;
    if (!ConvertSidToStringSidA(sidBuf.data(), &s)) {
        err = "SID conversion failed";
        return false;
    }
    sid = s;
    LocalFree(s);
    return true;
}

} // namespace zm
#endif
