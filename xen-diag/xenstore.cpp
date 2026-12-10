#include "xenstore.hpp"

#include <winioctl.h>
#include <setupapi.h>
#include <initguid.h>
#include <xeniface_ioctls.h>

#include <algorithm>
#pragma comment(lib, "setupapi.lib")

// A XenStore reply carries at most this many bytes (xen/include/public/io/xs_wire.h, XENSTORE_PAYLOAD_MAX).
// xeniface adds at most two terminators, so one buffer of this size answers every read and directory listing.
constexpr DWORD XENSTORE_PAYLOAD_MAX = 4096;
constexpr DWORD REPLY_BUFFER_SIZE = XENSTORE_PAYLOAD_MAX + 2;

// Finds the first present xeniface interface and returns its device path in *path.
static ProbeResult FindXenifaceDevice(std::wstring *path) {
    HDEVINFO set =
        SetupDiGetClassDevsW(&GUID_INTERFACE_XENIFACE, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return ProbeResult::Win32Error(GetLastError());

    ProbeResult result = ProbeResult::Unavailable("no xeniface device: the xeniface driver is not running");
    SP_DEVICE_INTERFACE_DATA iface{};
    iface.cbSize = sizeof(iface);
    if (SetupDiEnumDeviceInterfaces(set, nullptr, &GUID_INTERFACE_XENIFACE, 0, &iface)) {
        DWORD size = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &size, nullptr);
        std::vector<uint8_t> buf(std::max<size_t>(size, sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)));
        auto *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buf.data();
        detail->cbSize = sizeof(*detail);
        if (SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, (DWORD)buf.size(), nullptr, nullptr)) {
            *path = detail->DevicePath;
            result = ProbeResult::Success();
        } else {
            result = ProbeResult::Win32Error(GetLastError());
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return result;
}

XenStoreReader::XenStoreReader() {
    std::wstring path;
    open_ = FindXenifaceDevice(&path);
    if (!open_.Ok())
        return;

    // Read access suffices: the store IOCTLs are FILE_ANY_ACCESS and this reader never writes.
    handle_ =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
        open_ = ProbeResult::Win32Error(GetLastError());
        if (open_.code == ERROR_ACCESS_DENIED)
            open_.note = "the xeniface device may require an elevated prompt";
    }
}

XenStoreReader::~XenStoreReader() {
    if (handle_ != INVALID_HANDLE_VALUE)
        CloseHandle(handle_);
}

ProbeResult XenStoreReader::Query(DWORD code, const std::string &path, std::vector<char> *out) const {
    if (!open_.Ok())
        return open_;

    std::vector<char> in(path.begin(), path.end());
    in.push_back('\0');
    out->assign(REPLY_BUFFER_SIZE, '\0');
    DWORD returned = 0;
    if (!DeviceIoControl(
            handle_,
            code,
            in.data(),
            (DWORD)in.size(),
            out->data(),
            (DWORD)out->size(),
            &returned,
            nullptr)) {
        DWORD err = GetLastError();
        ProbeResult r = ProbeResult::Win32Error(err);
        if (err == ERROR_FILE_NOT_FOUND)
            r.note = "no such key";
        return r;
    }

    // The reply comes from the driver; never trust its length beyond the buffer.
    if (returned > out->size())
        return ProbeResult::Unavailable("reply longer than the buffer");
    out->resize(returned);
    return ProbeResult::Success();
}

ProbeResult XenStoreReader::Read(const std::string &path, std::string *value) const {
    std::vector<char> reply;
    ProbeResult r = Query(IOCTL_XENIFACE_STORE_READ, path, &reply);
    if (!r.Ok())
        return r;

    // Reply: one NUL-terminated string.
    auto end = std::find(reply.begin(), reply.end(), '\0');
    if (end == reply.end())
        return ProbeResult::Unavailable("unterminated reply");
    value->assign(reply.begin(), end);
    return r;
}

ProbeResult XenStoreReader::Directory(const std::string &path, std::vector<std::string> *children) const {
    std::vector<char> reply;
    ProbeResult r = Query(IOCTL_XENIFACE_STORE_DIRECTORY, path, &reply);
    if (!r.Ok())
        return r;

    // Reply: NUL-terminated names, then an empty string. Every name must end inside the reply.
    children->clear();
    auto pos = reply.begin();
    for (;;) {
        auto end = std::find(pos, reply.end(), '\0');
        if (end == reply.end())
            return ProbeResult::Unavailable("unterminated reply");
        if (end == pos)
            break;
        children->emplace_back(pos, end);
        pos = end + 1;
    }
    return r;
}
