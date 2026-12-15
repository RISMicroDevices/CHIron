#include "chi_lunatic_core.hpp"

namespace CHI::Lunatic {
    namespace {

        bool IsStashSnoop(uint16_t opcode) noexcept
        {
            return opcode == CHI::Eb::Opcodes::SNP::SnpUniqueStash ||
                opcode == CHI::Eb::Opcodes::SNP::SnpMakeInvalidStash ||
                opcode == CHI::Eb::Opcodes::SNP::SnpStashUnique ||
                opcode == CHI::Eb::Opcodes::SNP::SnpStashShared;
        }

        bool IsSharedIndependentStash(uint16_t opcode) noexcept
        {
            return opcode == CHI::Eb::Opcodes::REQ::StashOnceShared ||
                opcode == CHI::Eb::Opcodes::REQ::StashOnceSepShared;
        }

    }

    bool Core::Impl::PrepareDataPullTransaction(Transaction& transaction, NodeId stashee,
                                                DataBufferId dbid, uint8_t qos, uint8_t traceTag)
    {
        FlowState& flow = flows.at(transaction.handle);
        if (flow.dataPullPending || flow.dataPullRunning)
        {
            Error(transaction.handle, "duplicate DataPull subflow");
            return false;
        }
        const auto parentClass = ClassifyRequest(transaction.request.opcode);
        flow.dataPullWriteStash = parentClass == RequestClass::ImmediateWrite;
        flow.dataPullHomeDataAvailable = transaction.homeHit;
        Request& request = flow.dataPullRequest;
        request.source = stashee;
        request.target = nodeId;
        request.txnId = dbid;
        request.address = transaction.request.address;
        request.opcode = !flow.dataPullWriteStash && IsSharedIndependentStash(transaction.request.opcode)
            ? CHI::Eb::Opcodes::REQ::ReadNotSharedDirty : CHI::Eb::Opcodes::REQ::ReadUnique;
        request.size = 6;
        request.qos = qos;
        request.memAttr = CHI::Eb::MemAttrs::WriteBack_Allocate;
        request.snpAttr = 1;
        request.traceTag = traceTag;
        request.nonSecure = transaction.request.nonSecure;
        request.allowRetry = false;
        request.expCompAck = true;
        flow.dataPullPending = true;
        return true;
    }

    void Core::Impl::StartDataPullTransaction(Transaction& transaction)
    {
        FlowState& flow = flows.at(transaction.handle);
        if (flow.allocatedDBIDValid)
            (void)snoopIdAllocator.Release(flow.allocatedDBID);
        (void)tracker.UnbindDBID(transaction.request.source, transaction.dbid);
        auto implied = std::make_unique<Transaction>(transaction.handle, flow.dataPullRequest,
                                                     transaction.actionAge);
        if (!tracker.AttachDataPull(transaction.handle, std::move(implied)))
        {
            flow.dataPullPending = false;
            Error(transaction.handle, "unable to attach DataPull subflow");
            transaction.canceled = true;
            transaction.phase = Phase::Commit;
            transaction.readyTime = time;
            return;
        }

        FlowState next;
        next.requestBufferOwned = flow.requestBufferOwned;
        next.snoopWaveOwned = flow.snoopWaveOwned;
        next.responseOwned = flow.responseOwned;
        next.backendOperationOwned = flow.backendOperationOwned;
        next.baselineOperationOwned = flow.baselineOperationOwned;
        next.assignedClass = flow.assignedClass;
        next.classOwned = flow.classOwned;
        next.baselineLine = flow.baselineLine;
        next.snoopLine = flow.snoopLine;
        next.victimLinked = flow.victimLinked;
        next.victimLine = flow.victimLine;
        next.separatedResponse = options.separatedReadResponse;
        next.separatedBackendRead = options.separatedBackendRead;
        next.dmtActive = options.dmtEnabled && options.backend == BackendKind::CHI &&
            !flow.dataPullWriteStash;
        next.dataPullRunning = true;
        next.dataPullWriteStash = flow.dataPullWriteStash;
        next.dataPullHomeDataAvailable = transaction.homeHit;
        flows.at(transaction.handle) = std::move(next);

        Transaction& active = *tracker.Find(transaction.handle);
        active.phase = Phase::Receive;
        active.readyTime = ScheduleResult(active, SchedulePoint::RequestBuffer,
            Bank(active).pipeline.SaturatingAdd(time, 1));
    }

    bool Core::Impl::HandleDataPullResponse(Transaction& transaction, const Response& flit)
    {
        return HandleDataPullResponse(transaction, flit.source, flit.dbid, flit.fwdState,
                                      flit.qos, flit.traceTag);
    }

    bool Core::Impl::HandleDataPullResponse(Transaction& transaction, const Data& flit)
    {
        return HandleDataPullResponse(transaction, flit.source, flit.dbid, flit.dataSource,
                                      flit.qos, flit.traceTag);
    }

    bool Core::Impl::HandleDataPullResponse(Transaction& transaction, NodeId stashee,
                                            DataBufferId dbid, uint8_t dataPull,
                                            uint8_t qos, uint8_t traceTag)
    {
        const bool stashSnoop = IsStashSnoop(SnoopOpcode(transaction, flows.at(transaction.handle), stashee));
        if (dataPull == 0 || !stashSnoop)
            return true;
        if (dataPull != 1)
        {
            Error(transaction.handle, "reserved DataPull encoding");
            return false;
        }

        FlowState& flow = flows.at(transaction.handle);
        if (const auto existing = flow.dataPullIds.find(stashee); existing != flow.dataPullIds.end())
        {
            if (existing->second != dbid)
            {
                Error(transaction.handle, "inconsistent DataPull response DBID");
                return false;
            }
            return true;
        }
        flow.dataPullIds.emplace(stashee, dbid);
        if (!PrepareDataPullTransaction(transaction, stashee, dbid, qos, traceTag))
        {
            flow.dataPullIds.erase(stashee);
            return false;
        }
        return true;
    }

}
