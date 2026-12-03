#pragma once
#include "mapping.hpp"
#include <functional>

// 在调用线程消费设备和网络完成包，另起一个线程向可能等待的驱动提交 FETCH。
void runMappingIo(MappingSession& session, HANDLE adapter, UINT64 connectionId,
                  HANDLE ready, const std::function<void()>& removeDevice);
