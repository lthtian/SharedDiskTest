#pragma once
#include "net.hpp"
#include "wnbd_ioctl.h"

std::string instance(const std::string& exportName);
// SHOW returns the mapping properties, but does not populate ConnectionId.
inline bool matchesMapping(const WNBD_PROPERTIES& props, const std::string& name, DWORD expectedPid) {
    return name == props.InstanceName && std::strcmp(props.Owner, "MiniWnbd") == 0 &&
           (!expectedPid || static_cast<DWORD>(props.Pid) == expectedPid);
}

enum class Removal { safeEject, shutdownDisconnect };
void unmap(const std::string& name, DWORD expectedPid = 0, Removal mode = Removal::safeEject);

class MappingSession;
void runMapping(MappingSession& session, const std::string& name, HANDLE ready = nullptr);
void initializeClientLog(bool service);
int runService(const char* host, const char* port, std::vector<std::string> exports,
               uint64_t localWritebackBytes, uint64_t imageLocalWritebackBytes);
