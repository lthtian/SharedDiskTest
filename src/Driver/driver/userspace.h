/*
 * Copyright (c) 2019 SUSE LLC
 *
 * Licensed under LGPL-2.1 (see LICENSE)
 */

#ifndef USERSPACE_H
#define USERSPACE_H 1

#include "driver.h"
#include "wnbd_ioctl.h"
#include "scsi_driver_extensions.h"

NTSTATUS
WnbdParseUserIOCTL(_In_ PWNBD_EXTENSION DeviceExtension,
                   _In_ PIRP Irp);

NTSTATUS
WnbdCreateConnection(_In_ PWNBD_EXTENSION DeviceExtension,
                     _In_ PWNBD_PROPERTIES Properties,
                     _In_ PWNBD_CONNECTION_INFO ConnectionInfo);

NTSTATUS
WnbdDeleteConnection(_In_ PWNBD_EXTENSION DeviceExtension,
                     _In_ PCHAR InstanceName);

VOID
WnbdInitScsiIds();

VOID
WnbdDeviceMonitorThread(_In_ PVOID Context);

#endif
