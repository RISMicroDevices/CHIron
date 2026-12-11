#include "common.hpp"

#include <limits>

using namespace CHI::Lunatic;
using namespace LunaticTest;

LUNATIC_TEST(Stage8SameLineOwnerRetiresBeforeLaterOwnerCommits)
{
    Options options;
    Core::Impl impl(2, options, std::make_shared<EventHub>());
    const LineKey line = LineKey::FromAddress(0x80012000, false);

    const auto makeRequest = [&](NodeId source, TransactionId txnId) {
        Request request{};
        request.source = source;
        request.target = 2;
        request.txnId = txnId;
        request.address = line.address;
        request.opcode = CHI::Eb::Opcodes::REQ::MakeUnique;
        request.size = 6;
        request.expCompAck = true;
        request.memAttr = CHI::Eb::MemAttrs::WriteBack_Allocate;
        request.snpAttr = 1;
        return request;
    };

    impl.nextAge = 985;
    impl.AdmitRequest(makeRequest(5, 32), std::numeric_limits<size_t>::max());
    Transaction* first = impl.tracker.FindRequest(5, 32);
    LUNATIC_CHECK(first && first->handle == 0);
    first->phase = Phase::Hazard;
    first->readyTime = 0;
    impl.Advance(*first);
    LUNATIC_CHECK(first->phase == Phase::Lookup);
    LUNATIC_CHECK(impl.Bank(line).hazards.IsHead(first->handle, line));

    impl.nextAge = 984;
    impl.AdmitRequest(makeRequest(4, 31), std::numeric_limits<size_t>::max());
    Transaction* later = impl.tracker.FindRequest(4, 31);
    LUNATIC_CHECK(later && later->handle == 1);
    LUNATIC_CHECK((impl.Bank(line).hazards.Order(line) == std::vector<TransactionHandle>{ first->handle, later->handle }));
    LUNATIC_CHECK(impl.Bank(line).hazards.IsHead(first->handle, line));
    LUNATIC_CHECK(impl.Bank(line).hazards.Validate());

    later->phase = Phase::Hazard;
    later->readyTime = 0;
    impl.Advance(*later);
    LUNATIC_CHECK(later->phase == Phase::Hazard);
    LUNATIC_CHECK(later->wait == WaitReason::SameLine);
    LUNATIC_CHECK(first->phase == Phase::Lookup);

    first->phase = Phase::Commit;
    impl.Retire(first->handle);
    LUNATIC_CHECK(impl.Bank(line).hazards.IsHead(later->handle, line));
    impl.Advance(*later);
    LUNATIC_CHECK(later->phase == Phase::Lookup);
    LUNATIC_CHECK(later->wait == WaitReason::None);

    later->phase = Phase::Commit;
    impl.Retire(later->handle);
    LUNATIC_CHECK(impl.tracker.Empty());
    LUNATIC_CHECK(impl.Bank(line).hazards.Empty());
    LUNATIC_CHECK(impl.errors.empty());
    LUNATIC_CHECK(impl.ValidateInvariants());
    LUNATIC_CHECK(!impl.HasInflight());
}
