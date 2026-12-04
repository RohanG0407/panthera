/*
 * Copyright (c) 2024-2025 Ampere Computing. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "ampere/core/prefetchers/oracle.h"
#include "ampere/uarch_common/memop.h"
#include "ampere/uarch_common/memreq.h"

namespace ampere::core {

template<>
Fetch OraclePrefetcher<Fetch>::make_prefetch_request(Fetch req, ProgramCounter addr, bool prefetch_into_requester)
{
    return make_child<Fetch>(req, addr, 0);
}

template<>
std::optional<uint64_t> OraclePrefetcher<Fetch>::request_access_hint(Fetch req) const
{
    // A fetch is numbered by the fetch unit, not by instruction
    return {};
}

template<>
bool OraclePrefetcher<Fetch>::is_code_request(Fetch req) const
{
    return true;
}

template<>
bool OraclePrefetcher<Fetch>::should_train(Fetch req) const
{
    return true;
}

template<>
MemReq OraclePrefetcher<MemReq>::make_prefetch_request(MemReq req, PhysAddr addr, bool prefetch_into_requester)
{
    return make_child<MemReq>(req,
                              MemReqObj::prefetch(addr.value(),
                                                  addr,
                                                  prefetch_into_requester ? req->origin : MemOp::Requester::PREFETCH,
                                                  MemOp::PrefetchType::NONE,
                                                  req->page_size));
}

template<>
std::optional<uint64_t> OraclePrefetcher<MemReq>::request_access_hint(MemReq req) const
{
    // Code requests carry the id of their fetch buffer entry
    if (request_id_is_instruction && !is_code_request(req) && req->id > 0)
        return req->id;
    return {};
}

template<>
bool OraclePrefetcher<MemReq>::is_code_request(MemReq req) const
{
    return req->origin == uarch_common::MemOp::ICF;
}

template<>
bool OraclePrefetcher<MemReq>::should_train(MemReq req) const
{
    // An LSU request carries its instruction's number, which is negative on
    // the wrong path (archx::inum_t). The oracle's driver follows the correct
    // path only, so a wrong-path access is not one it can place. Id 0 is no
    // instruction's number (evictions use it), so it is found by address.
    // Tigris counts its requests from 0, so they are never wrong-path.
    return !req->from_prefetch
           && ((include_code && req->origin == uarch_common::MemOp::ICF)
               || (include_data
                   && (req->origin == uarch_common::MemOp::LSU || req->origin == uarch_common::MemOp::LSU_PREFETCH)
                   && req->id >= 0));
}

CP_Oracle::CP_Oracle(sc_core::sc_module_name name) : OraclePrefetcher<Fetch>(name) {}

L2P_Oracle::L2P_Oracle(sc_core::sc_module_name name) : OraclePrefetcher<MemReq>(name) {}

} // namespace ampere::core

/*
 * vim: sw=4:ts=4:et:si:cindent:cino=\:0,(0,g0,t0:
 */
