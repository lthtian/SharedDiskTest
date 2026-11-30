#define _NTSCSI_USER_MODE_
#include <windows.h>
#include <gtest/gtest.h>
#include "../src/Driver/driver/io_opcode.h"

TEST(DriverOpcode, ForwardsReadWriteAndFlush) {
    for (int op : {SCSIOP_READ6, SCSIOP_READ, SCSIOP_READ12, SCSIOP_READ16})
        EXPECT_EQ(ScsiOpToWnbdReqType(op), WnbdReqTypeRead) << op;
    for (int op : {SCSIOP_WRITE6, SCSIOP_WRITE, SCSIOP_WRITE12, SCSIOP_WRITE16})
        EXPECT_EQ(ScsiOpToWnbdReqType(op), WnbdReqTypeWrite) << op;
    for (int op : {SCSIOP_SYNCHRONIZE_CACHE, SCSIOP_SYNCHRONIZE_CACHE16})
        EXPECT_EQ(ScsiOpToWnbdReqType(op), WnbdReqTypeFlush) << op;
}

TEST(DriverOpcode, KeepsDiscoveryLocalAndExcludesTrimAndReservations) {
    for (int op : {SCSIOP_INQUIRY, SCSIOP_READ_CAPACITY, SCSIOP_REPORT_LUNS,
                   SCSIOP_UNMAP, SCSIOP_PERSISTENT_RESERVE_IN, SCSIOP_PERSISTENT_RESERVE_OUT})
        EXPECT_EQ(ScsiOpToWnbdReqType(op), WnbdReqTypeUnknown) << op;
}
