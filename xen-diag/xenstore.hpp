#pragma once

#include "common.hpp"

#include <string>
#include <vector>

// Read-only XenStore access through the xeniface driver's IOCTL interface (xeniface/include/xeniface_ioctls.h).
//
// The constructor opens the first present xeniface device interface and the destructor closes it; Opened()
// reports how opening ended. A path without a leading '/' is relative to this domain's home directory
// (/local/domain/<domid>). xeniface accepts only paths made of letters, digits, '-', '_' and '/'.
// Not thread-safe: use one reader per thread.
class XenStoreReader {
public:
    XenStoreReader();
    ~XenStoreReader();
    XenStoreReader(const XenStoreReader &) = delete;
    XenStoreReader &operator=(const XenStoreReader &) = delete;

    const ProbeResult &Opened() const {
        return open_;
    }

    // Reads the value at path into *value.
    ProbeResult Read(const std::string &path, std::string *value) const;
    // Lists the names of the immediate children of path into *children.
    ProbeResult Directory(const std::string &path, std::vector<std::string> *children) const;

private:
    // Sends path to the IOCTL and returns the output bytes in *out.
    ProbeResult Query(DWORD code, const std::string &path, std::vector<char> *out) const;

    HANDLE handle_ = INVALID_HANDLE_VALUE;
    ProbeResult open_;
};
