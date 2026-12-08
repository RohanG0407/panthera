//
// Copyright (c) 2024 Ampere Computing. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//

#include <gmock/gmock.h>

#include <set>

#include "ampere/archx/addr.h"
#include "ampere/archx/furiosa.h"
#include "ampere/archx/instruction_simple.h"
#include "ampere/archx/page_size.h"
#include "ampere/core/backend_prefetcher.h"
#include "ampere/core/instruction.h"
#include "ampere/core/prefetchers/l1p_oracle.h"
#include "ampere/core/prefetchers/oracle.h"
#include "ampere/core/uop.h"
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

MATCHER_P(BackendMemReqAddr, addr, "")
{
    return (arg.virt_addr == addr);
}

// Tigris numbers its requests in order instead of by instruction
struct TestL2P_Oracle : core::L2P_Oracle
{
    using core::L2P_Oracle::L2P_Oracle;
    using core::L2P_Oracle::request_id_is_instruction;
};

struct OraclePrefetcherTest : ampere::core::TestModule
{
    archx::MockDriver driver;
    TestL2P_Oracle prefetcher;

    sc::MockPutter<MemReq> prefetch_requests;

    explicit OraclePrefetcherTest(bool instruction_hints = true, bool include_code = false)
        : TestModule({{"prefetcher.initial_offset", "32"},
                      {"prefetcher.use_instruction_id_as_hint", instruction_hints ? "true" : "false"},
                      {"prefetcher.include_code", include_code ? "true" : "false"}}),
          prefetcher("prefetcher")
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
// start. Instruction n, at address 4n, loads line n, except UNRECORDED, which
// is a nop: an instruction whose access the oracle does not record.
struct LongStream
{
    static constexpr int64_t LENGTH = 32 * 1024;
    static constexpr int64_t UNRECORDED = 10;
    static constexpr uint32_t LDR_B_32_OPCODE = 0b00'111'0'01'01'000000000000'00000'00000;

    struct NumberedInstruction : archx::InstructionSimple
    {
        NumberedInstruction(int64_t id, uint32_t opcode)
            : InstructionSimple(
                  archx::ProgramCounter(id * 4), opcode, archx::VirtAddr(id * archx::VirtAddr::LINE_SIZE)),
              id(id)
        {
        }
        archx::inum_t inum() const override { return {id}; }
        bool wrong_path() const override { return inum().wrong_path(); }

        int64_t id;
    };

    int64_t fetched = 0;

    void expect_fetches(archx::MockDriver& driver)
    {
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
};

struct OraclePrefetcherLongStreamTest : OraclePrefetcherTest, LongStream
{
    using OraclePrefetcherTest::OraclePrefetcherTest;

    void SetUp() override
    {
        OraclePrefetcherTest::SetUp();
        expect_fetches(driver);
        get_event_stream()->enable();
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
    EXPECT_EQ(event_count("prefetcher.unrecorded"), 1);
    EXPECT_EQ(event_count("prefetcher.context_unknown"), 0);

    auto req = make_load(UNRECORDED + 1, line_addr(UNRECORDED + 1));
    prefetcher.train(0, req, false, false, true, {});
}

TEST_F(OraclePrefetcherLongStreamTest, RequestIdThatIsNotAnInstructionNumber)
{
    // Found by its address, as access 0: not as the access of instruction 5000
    EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(34)))).Times(1);

    prefetcher.request_id_is_instruction = false;
    auto req = make_load(5000, line_addr(1));
    prefetcher.train(0, req, false, false, true, {});
}

struct OraclePrefetcherNoInstructionHintsTest : OraclePrefetcherLongStreamTest
{
    OraclePrefetcherNoInstructionHintsTest() : OraclePrefetcherLongStreamTest(false) {}
};

TEST_F(OraclePrefetcherNoInstructionHintsTest, FoundByAddress)
{
    // Found by its address, as access 0
    EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(34)))).Times(1);

    auto req = make_load(1, line_addr(1));
    prefetcher.train(0, req, false, false, true, {});
}

struct OraclePrefetcherCodeTest : OraclePrefetcherLongStreamTest
{
    OraclePrefetcherCodeTest() : OraclePrefetcherLongStreamTest(true, true) {}
};

TEST_F(OraclePrefetcherCodeTest, CodeRequestFoundByAddress)
{
    // A code request carries the id of its fetch buffer entry. Line 6 holds
    // instructions 96 to 111, so the request is access 95 (instruction 96), and
    // access 127 (instruction 128) is on line 8.
    EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(8)))).Times(1);

    auto req = make<MemReq>(MemReqObj::code(3, line_addr(6)));
    prefetcher.train(0, req, false, false, true, {});
}

TEST_F(OraclePrefetcherCodeTest, CodeRequestNearTheCoreIsFound)
{
    // The load of instruction 100 is data access 98 (instruction 10 records
    // none), whose prefetch, access 130, is on line 132. Line 8 holds
    // instructions 128 to 143, just ahead of the core: the code request is
    // access 127, whose prefetch, access 159 (instruction 160), is on line 10.
    {
        testing::InSequence seq;
        EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(132))));
        EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(10))));
    }

    prefetcher.train(0, make_load(100, line_addr(100)), false, false, true, {});
    prefetcher.train(0, make<MemReq>(MemReqObj::code(3, line_addr(8))), false, false, true, {});
    EXPECT_EQ(event_count("prefetcher.context_unknown"), 0);
}

TEST_F(OraclePrefetcherCodeTest, CodeRequestFarFromTheCoreIsUnknown)
{
    // Line 1250 holds instructions 20000 to 20015, far past the core at
    // instruction 100. Without a bound, the oracle would read the stream up to
    // there and jump to it.
    EXPECT_CALL(prefetch_requests, put(MemReqAddr(line_addr(132)))).Times(1);

    prefetcher.train(0, make_load(100, line_addr(100)), false, false, true, {});
    prefetcher.train(0, make<MemReq>(MemReqObj::code(3, line_addr(1250))), false, false, true, {});
    EXPECT_EQ(event_count("prefetcher.context_unknown"), 1);
    EXPECT_LT(fetched, 20000);
}

TEST_F(OraclePrefetcherCodeTest, CodeRequestBeforeAnyDataRequestIsLookedForNearTheStart)
{
    // At the start of a run the warmed L1D can hit while code misses, so a code
    // request can reach the L2 before any load does. Line 1250 (instructions
    // 20000 to 20015) is far past the start: without a bound the oracle would
    // read the stream up to there, or give up and stop the simulation.
    EXPECT_CALL(prefetch_requests, put(_)).Times(0);

    prefetcher.train(0, make<MemReq>(MemReqObj::code(3, line_addr(1250))), false, false, true, {});
    EXPECT_EQ(event_count("prefetcher.context_unknown"), 1);
    EXPECT_LT(fetched, 20000);
}

struct L1OraclePrefetcherTest : ampere::core::TestModule, LongStream
{
    archx::MockDriver driver;
    core::L1P_Oracle prefetcher;

    sc::MockPutter<core::BackendMemReq> prefetch_requests;

    L1OraclePrefetcherTest() : TestModule({{"prefetcher.initial_offset", "32"}}), prefetcher("prefetcher")
    {
        prefetcher.prefetch_request.bind(prefetch_requests);
        prefetcher.connect(driver);
    }

    void SetUp() override
    {
        archx::Instruction::set_decoders({"furiosa"});
        EXPECT_CALL(prefetch_requests, can_put()).WillRepeatedly(Return(true));
        expect_fetches(driver);
    }

    auto make_load(int64_t id, archx::VirtAddr addr)
    {
        std::shared_ptr<archx::Instruction> archx_instruction =
            std::make_shared<NumberedInstruction>(id, LDR_B_32_OPCODE);
        auto archx_uops = archx::furiosa::decode(archx_instruction->opcode());
        auto instruction = sc::trans_make<core::Instruction>(std::move(archx_instruction), nullptr);
        core::BackendMemReq req;
        req.virt_addr = addr;
        req.uop = sc::trans_make<core::Uop>(std::move(archx_uops[0]), std::move(instruction));
        return req;
    }

    inline static archx::VirtAddr line_addr(uint64_t index)
    {
        return archx::VirtAddr(index * archx::VirtAddr::LINE_SIZE);
    }
};

TEST_F(L1OraclePrefetcherTest, WrongPathRequestIsIgnored)
{
    // Access 32, which is 32 after the access of instruction 1
    EXPECT_CALL(prefetch_requests, put(BackendMemReqAddr(line_addr(34)))).Times(1);

    // Wrong-path instructions have negative numbers
    prefetcher.issue(0, make_load(-98, line_addr(LENGTH + 1)));
    EXPECT_EQ(fetched, 0);

    prefetcher.issue(0, make_load(1, line_addr(1)));
}

// An L1D oracle that asks the L1D which lines it holds. The stream's physical
// addresses are its virtual ones.
struct L1OraclePrefetcherResidencyTest : L1OraclePrefetcherTest
{
    std::set<uint64_t> resident_lines;

    L1OraclePrefetcherResidencyTest()
    {
        prefetcher.connect_residency([this](archx::PhysAddr line) { return resident_lines.count(line.value()) > 0; });
    }

    inline static archx::PhysAddr phys_line_addr(uint64_t index) { return archx::PhysAddr(line_addr(index).value()); }
};

TEST_F(L1OraclePrefetcherResidencyTest, EvictedLineIsPrefetchedAgain)
{
    // Access 32, on line 34. The L1D filled line 34 and has since evicted it,
    // which it does not tell the oracle.
    EXPECT_CALL(prefetch_requests, put(BackendMemReqAddr(line_addr(34)))).Times(1);

    prefetcher.fill(0, core::BackendMemReq(line_addr(34), phys_line_addr(34)), false, false);
    prefetcher.issue(0, make_load(1, line_addr(1)));
}

TEST_F(L1OraclePrefetcherResidencyTest, ResidentLineIsSkipped)
{
    // Access 32, on line 34, is in the L1D, so the oracle takes access 31, on line 33
    EXPECT_CALL(prefetch_requests, put(BackendMemReqAddr(line_addr(33)))).Times(1);

    resident_lines.insert(phys_line_addr(34).value());
    prefetcher.issue(0, make_load(1, line_addr(1)));
}

TEST_F(L1OraclePrefetcherResidencyTest, LineEvictedAfterItIsReadIsPrefetched)
{
    // Instruction 1 reads the stream well past access 47, on line 49, while
    // line 49 is in the L1D. Line 49 is then evicted, before instruction 17,
    // whose access is 15, takes access 47.
    {
        testing::InSequence seq;
        EXPECT_CALL(prefetch_requests, put(BackendMemReqAddr(line_addr(34))));
        EXPECT_CALL(prefetch_requests, put(BackendMemReqAddr(line_addr(49))));
    }

    resident_lines.insert(phys_line_addr(49).value());
    prefetcher.issue(0, make_load(1, line_addr(1)));
    EXPECT_GT(fetched, 49);

    resident_lines.clear();
    prefetcher.issue(0, make_load(17, line_addr(17)));
}

/*
 * vim: sw=4:ts=4:et:si:cindent:cino=\:0,(0,g0,t0:
 */
