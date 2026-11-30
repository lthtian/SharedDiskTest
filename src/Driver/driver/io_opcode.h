/* SPDX-License-Identifier: LGPL-2.1-only
 * Derived from Cloudbase WNBD util.h, Copyright (c) 2019 SUSE LLC.
 */
#pragma once
#ifdef _NTSCSI_USER_MODE_
#include <scsi.h>
#else
#include <storport.h>
#endif
#include "wnbd_ioctl.h"

// Only these commands are forwarded to the user-mode disk backend.
// Discovery and device management commands are handled inside the miniport.
static inline WnbdRequestType ScsiOpToWnbdReqType(int opcode)
{
    switch (opcode) {
    case SCSIOP_READ6:
    case SCSIOP_READ:
    case SCSIOP_READ12:
    case SCSIOP_READ16:
        return WnbdReqTypeRead;
    case SCSIOP_WRITE6:
    case SCSIOP_WRITE:
    case SCSIOP_WRITE12:
    case SCSIOP_WRITE16:
        return WnbdReqTypeWrite;
    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_SYNCHRONIZE_CACHE16:
        return WnbdReqTypeFlush;
    default:
        return WnbdReqTypeUnknown;
    }
}
