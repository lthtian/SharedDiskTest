#include "nbd_queue.hpp"
#include <gtest/gtest.h>

namespace {
Request makeRequest(uint16_t op, uint64_t id) {
    static const std::string peer = "127.0.0.1", name = "F";
    return std::make_shared<NbdRequest>(NbdRequest{{peer, name, id, 0}, op, 0, 0, 0, {}});
}

TEST(NbdRequestQueueTest, TwoReadsMayCompleteInReverseOrderAndLaterBarriersStayInOrder) {
    NbdRequestQueue queue;
    const auto read1 = makeRequest(nbd::read, 1), read2 = makeRequest(nbd::read, 2);
    const auto write = makeRequest(nbd::write, 3), flush = makeRequest(nbd::flush, 4);
    const auto read5 = makeRequest(nbd::read, 5), finish = makeRequest(nbd::finishSession, 6);
    for (const auto& request : {read1, read2, write, flush, read5, finish}) queue.push(request);

    ASSERT_EQ(read1, queue.takeReady());
    ASSERT_EQ(read2, queue.takeReady());
    EXPECT_FALSE(queue.takeReady());
    queue.complete(read2);
    EXPECT_FALSE(queue.takeReady());
    queue.complete(read1);

    for (const auto& request : {write, flush, read5, finish}) {
        ASSERT_EQ(request, queue.takeReady());
        EXPECT_FALSE(queue.takeReady());
        queue.complete(request);
    }
}
}
