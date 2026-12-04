//
// Copyright (c) 2024 Ampere Computing. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//

#include <gmock/gmock.h>

#include "ampere/archx/addr.h"
#include "ampere/archx/instruction_simple.h"
#include "ampere/archx/page_size.h"
#include "ampere/core/prefetchers/oracle.h"
#include "ampere/sc/testing/test_module.h"
#include "ampere/sc/testing/test_interfaces.h"
#include "ampere/archx/testing/mock_driver.h"
#include "ampere/uarch_common/memreq.h"
#include "ampere/uarch_common/memop.h"

using archx::operator""_pa;
using archx::operator""_va;
using archx::operator""_pc;

using ampere::core::MemReq;
using ampere::core::MemReqObj;
using ampere::core::MockTaker;

using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;
using ::testing::Throw;

MATCHER_P(MemReqAddr, addr, "")
{
    return (arg->phys_addr == addr);
}

struct OraclePrefetcherTest : ampere::core::TestModule
{
    archx::MockDriver driver;
    core::L2P_Oracle prefetcher;

    sc::MockPutter<MemReq> prefetch_requests;

    OraclePrefetcherTest() : TestModule({{"prefetcher.initial_offset", "32"}}), prefetcher("prefetcher")
    {
        prefetcher.prefetch_request.bind(prefetch_requests);
        prefetcher.connect(driver);
    }

    void SetUp() override
    {
        archx::Instruction::set_decoders({"furiosa"});
        EXPECT_CALL(prefetch_requests, can_put()).WillRepeatedly(Return(true));
    }

    auto make_load(archx::PhysAddr addr)
    {
        return make<MemReq>(MemReqObj::load(
            0, 0x0_pc, addr, archx::VirtAddr(addr.value()), 8, 1, ampere::archx::PageSize::Size::PS_4KB));
    }

    inline static archx::PhysAddr line_addr(uint64_t index)
    {
        return archx::PhysAddr(index * archx::PhysAddr::LINE_SIZE);
    }
};

TEST_F(OraclePrefetcherTest, StopMeasurement)
{
    EXPECT_CALL(driver, next_pc(nullptr)).WillOnce(Return(0x0_pc));
    EXPECT_CALL(driver, fetch(_)).WillOnce(Throw(std::runtime_error("stopped")));

    auto req = make_load(0x0_pa);
    prefetcher.train(0, req, false, false, true, {});
}

struct OraclePrefetcherSequenceTest : OraclePrefetcherTest
{
    void SetUp() override
    {
        OraclePrefetcherTest::SetUp();
        {
            testing::InSequence seq;

            for (uint64_t i = 1; i <= 64; ++i) {
                archx::ProgramCounter pc{i * 4};
                EXPECT_CALL(driver, next_pc(nullptr)).WillOnce(Return(pc));
                EXPECT_CALL(driver, fetch(pc))
                    .WillOnce(Return(driver.return_load(pc, archx::VirtAddr(i * ampere::archx::VirtAddr::LINE_SIZE))));
                EXPECT_CALL(driver, commit(_));
            }

            EXPECT_CALL(driver, next_pc(nullptr)).WillRepeatedly(Return(0x0_pc));
            EXPECT_CALL(driver, fetch(_)).WillRepeatedly(Throw(std::runtime_error("stopped")));
        }
    }
};

TEST_F(OraclePrefetcherSequenceTest, Initial)
{
    EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(33)))).Times(1);

    auto req = make_load(line_addr(1));
    prefetcher.train(0, req, false, false, true, {});
}

TEST_F(OraclePrefetcherSequenceTest, StopsAtEnd)
{
    {
        testing::InSequence seq;
        for (size_t i = 1; i <= 32; ++i)
            EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(32 + i))));
    }

    for (size_t i = 1; i <= 32; ++i) {
        auto req = make_load(line_addr(i));
        prefetcher.train(0, req, false, false, true, {});
        tick();
    }
}

TEST_F(OraclePrefetcherSequenceTest, FillAdjustsOffset)
{
    MemReq pref_req;
    auto capture_pref_req = [&](MemReq pf) {
        pref_req = pf;
    };
    {
        testing::InSequence seq;
        EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(33)))).WillOnce(Invoke(capture_pref_req));
        EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(25))));
    }

    auto req = make_load(line_addr(1));
    prefetcher.train(0, req, false, false, true, {});

    tick(8);

    ASSERT_TRUE(pref_req);
    prefetcher.fill(0, pref_req, true, true);

    tick();

    req = make_load(line_addr(17));
    prefetcher.train(0, req, false, false, true, {});
}

// A stream long enough that reading it to the end drops the blocks at its
// start. Instruction n loads line n, except UNRECORDED, which is a nop: an
// instruction whose access the oracle does not record.
struct OraclePrefetcherLongStreamTest : OraclePrefetcherTest
{
    static constexpr int64_t LENGTH = 32 * 1024;
    static constexpr int64_t UNRECORDED = 10;
    static constexpr uint32_t LDR_B_32_OPCODE = 0b00'111'0'01'01'000000000000'00000'00000;

    struct NumberedInstruction : archx::InstructionSimple
    {
        NumberedInstruction(int64_t id, uint32_t opcode)
            : InstructionSimple(archx::ProgramCounter(id * 4), opcode, archx::VirtAddr(line_addr(id).value())), id(id)
        {
        }
        archx::inum_t inum() const override { return {id}; }

        int64_t id;
    };

    int64_t fetched = 0;

    void SetUp() override
    {
        OraclePrefetcherTest::SetUp();

        auto fetch = [this](archx::ProgramCounter) -> std::shared_ptr<archx::Instruction> {
            if (fetched == LENGTH)
                throw std::runtime_error("No instructions remaining in stream");
            ++fetched;
            uint32_t opcode = fetched == UNRECORDED ? archx::nop_opcode : LDR_B_32_OPCODE;
            return std::make_shared<NumberedInstruction>(fetched, opcode);
        };
        EXPECT_CALL(driver, next_pc(nullptr)).WillRepeatedly(Return(0x0_pc));
        EXPECT_CALL(driver, fetch(_)).WillRepeatedly(Invoke(fetch));
        EXPECT_CALL(driver, commit(_)).Times(testing::AnyNumber());
    }

    auto make_load(int64_t id, archx::PhysAddr addr)
    {
        return make<MemReq>(MemReqObj::load(
            id, 0x0_pc, addr, archx::VirtAddr(addr.value()), 8, 1, ampere::archx::PageSize::Size::PS_4KB));
    }
};

TEST_F(OraclePrefetcherLongStreamTest, WrongPathRequestIsIgnored)
{
    // Access 32, which is 32 after the access of instruction 1
    EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(34)))).Times(1);

    // Wrong-path instructions have negative numbers
    auto wrong_path = make_load(-98, line_addr(LENGTH + 1));
    prefetcher.train(0, wrong_path, false, false, true, {});
    EXPECT_EQ(fetched, 0);

    auto req = make_load(1, line_addr(1));
    prefetcher.train(0, req, false, false, true, {});
}

TEST_F(OraclePrefetcherLongStreamTest, UnrecordedAccessKeepsPosition)
{
    // Access 41, which is 32 after the access of instruction 11
    EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(43)))).Times(1);

    auto unrecorded = make_load(UNRECORDED, line_addr(LENGTH + 1));
    prefetcher.train(0, unrecorded, false, false, true, {});
    EXPECT_LT(fetched, LENGTH / 2);

    auto req = make_load(UNRECORDED + 1, line_addr(UNRECORDED + 1));
    prefetcher.train(0, req, false, false, true, {});
}

/*
 * vim: sw=4:ts=4:et:si:cindent:cino=\:0,(0,g0,t0:
 */
