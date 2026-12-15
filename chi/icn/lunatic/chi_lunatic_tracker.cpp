#include "chi_lunatic_tracker.hpp"

namespace CHI::Lunatic {

    namespace {

        template<typename Index>
        void EraseHandle(Index& index, TransactionHandle handle) noexcept
        {
            for (auto it = index.begin(); it != index.end();) {
                if (it->second == handle)
                    it = index.erase(it);
                else
                    ++it;
            }
        }

    }

    Transaction* Tracker::Allocate(const Request& request, Time actionAge)
    {
        if (transactions.size() >= limit || transactions.size() >= size_t(INVALID_TRANSACTION))
            return nullptr;

        const RequestKey requestKey{ request.source, request.txnId };
        if (requestMap.find(requestKey) != requestMap.end())
            return nullptr;

        TransactionHandle handle = INVALID_TRANSACTION;
        for (size_t attempt = 0; attempt < limit; ++attempt) {
            const TransactionHandle candidate = nextHandle;
            nextHandle = (nextHandle + 1) % limit;
            if (candidate != INVALID_TRANSACTION && transactions.find(candidate) == transactions.end()) {
                handle = candidate;
                break;
            }
        }
        if (handle == INVALID_TRANSACTION)
            return nullptr;

        auto transaction = std::make_unique<Transaction>(handle, request, actionAge);
        auto [requestIt, requestInserted] = requestMap.emplace(requestKey, handle);
        if (!requestInserted)
            return nullptr;

        try {
            auto [transactionIt, inserted] = transactions.emplace(handle, std::move(transaction));
            if (!inserted) {
                requestMap.erase(requestIt);
                return nullptr;
            }

            return transactionIt->second.get();
        } catch (...) {
            requestMap.erase(requestIt);
            throw;
        }
    }

    bool Tracker::AttachDataPull(TransactionHandle handle, std::unique_ptr<Transaction> transaction)
    {
        const auto parent = transactions.find(handle);
        if (parent == transactions.end() || !transaction || transaction->handle != handle ||
            transaction->request.Line() != parent->second->request.Line() || dataPullTransactions.contains(handle))
            return false;
        dataPullTransactions.emplace(handle, std::move(transaction));
        return true;
    }

    Transaction* Tracker::Find(TransactionHandle handle) const noexcept
    {
        if (const auto dataPull = dataPullTransactions.find(handle); dataPull != dataPullTransactions.end())
            return dataPull->second.get();
        return FindParent(handle);
    }

    Transaction* Tracker::FindParent(TransactionHandle handle) const noexcept
    {
        auto it = transactions.find(handle);
        return it == transactions.end() ? nullptr : it->second.get();
    }

    Transaction* Tracker::FindRequest(NodeId source, TransactionId txnId) const noexcept
    {
        auto it = requestMap.find({ source, txnId });
        return it == requestMap.end() ? nullptr : Find(it->second);
    }

    Transaction* Tracker::FindDBID(NodeId source, DataBufferId dbid) const noexcept
    {
        auto it = dbidMap.find({ source, dbid });
        return it == dbidMap.end() ? nullptr : Find(it->second);
    }

    Transaction* Tracker::FindSnoop(NodeId source, TransactionId txnId) const noexcept
    {
        auto it = snoopMap.find({ source, txnId });
        return it == snoopMap.end() ? nullptr : Find(it->second);
    }

    Transaction* Tracker::FindMemory(NodeId source, TransactionId txnId) const noexcept
    {
        auto it = memoryMap.find({ source, txnId });
        return it == memoryMap.end() ? nullptr : Find(it->second);
    }

    bool Tracker::BindDBID(TransactionHandle handle, DataBufferId dbid)
    {
        Transaction* transaction = Find(handle);
        if (!transaction)
            return false;

        const RequestKey key{ transaction->request.source, dbid };
        if (dbidMap.find(key) != dbidMap.end())
            return false;

        for (const auto& [boundKey, boundHandle] : dbidMap) {
            if (boundHandle == handle && boundKey.source == transaction->request.source)
                return false;
        }

        auto [it, inserted] = dbidMap.emplace(key, handle);
        if (!inserted)
            return false;

        transaction->dbid = dbid;
        return true;
    }

    bool Tracker::RebindDBID(TransactionHandle handle, DataBufferId dbid)
    {
        Transaction* transaction = Find(handle);
        if (!transaction)
            return false;
        if (transaction->dbid == dbid)
            return true;

        const RequestKey currentKey{ transaction->request.source, transaction->dbid };
        const RequestKey nextKey{ transaction->request.source, dbid };
        if (dbidMap.find(nextKey) != dbidMap.end())
            return false;
        const auto current = dbidMap.find(currentKey);
        if (current == dbidMap.end() || current->second != handle)
            return false;

        dbidMap.erase(current);
        try {
            auto [next, inserted] = dbidMap.emplace(nextKey, handle);
            if (!inserted) {
                dbidMap.emplace(currentKey, handle);
                return false;
            }
            transaction->dbid = dbid;
            return true;
        } catch (...) {
            dbidMap.emplace(currentKey, handle);
            throw;
        }
    }

    bool Tracker::UnbindDBID(NodeId source, DataBufferId dbid)
    {
        return dbidMap.erase({ source, dbid }) != 0;
    }

    bool Tracker::BindSnoop(TransactionHandle handle, NodeId target, TransactionId txnId)
    {
        if (!Find(handle))
            return false;
        return snoopMap.emplace(RequestKey{ target, txnId }, handle).second;
    }

    bool Tracker::BindMemory(TransactionHandle handle, NodeId subordinate, TransactionId txnId)
    {
        if (!Find(handle))
            return false;
        return memoryMap.emplace(RequestKey{ subordinate, txnId }, handle).second;
    }

    bool Tracker::UnbindMemory(NodeId subordinate, TransactionId txnId)
    {
        return memoryMap.erase({ subordinate, txnId }) != 0;
    }

    bool Tracker::ReleaseRequestId(TransactionHandle handle)
    {
        Transaction* transaction = Find(handle);
        if (!transaction || transaction->requestIdReleased)
            return false;
        transaction->requestIdReleased = true;
        EraseHandle(requestMap, handle);
        return true;
    }

    bool Tracker::Retire(TransactionHandle handle)
    {
        auto it = transactions.find(handle);
        if (it == transactions.end())
            return false;

        EraseHandle(requestMap, handle);
        EraseHandle(dbidMap, handle);
        EraseHandle(snoopMap, handle);
        EraseHandle(memoryMap, handle);
        dataPullTransactions.erase(handle);
        transactions.erase(it);
        return true;
    }

    std::vector<TransactionHandle> Tracker::Handles() const
    {
        std::vector<TransactionHandle> handles;
        handles.reserve(transactions.size());
        for (const auto& [handle, transaction] : transactions) {
            (void)transaction;
            handles.push_back(handle);
        }
        return handles;
    }

    bool Tracker::Validate() const noexcept
    {
        if (transactions.size() > limit)
            return false;

        for (const auto& [handle, parent] : transactions) {
            if (handle == INVALID_TRANSACTION || !parent || parent->handle != handle)
                return false;

            const RequestKey key{ parent->request.source, parent->request.txnId };
            auto requestIt = requestMap.find(key);
            if (!parent->requestIdReleased && (requestIt == requestMap.end() || requestIt->second != handle))
                return false;
            if (parent->requestIdReleased && requestIt != requestMap.end() && requestIt->second == handle)
                return false;

            const Transaction* active = Find(handle);
            if (!active)
                return false;
            if (active->dbid != 0) {
                auto dbidIt = dbidMap.find({ active->request.source, active->dbid });
                if (dbidIt == dbidMap.end() || dbidIt->second != handle)
                    return false;
            }
        }

        for (const auto& [handle, dataPull] : dataPullTransactions) {
            const Transaction* parent = FindParent(handle);
            if (!parent || !dataPull || dataPull->handle != handle ||
                dataPull->request.Line() != parent->request.Line())
                return false;
        }

        for (const auto& [key, handle] : requestMap) {
            const Transaction* parent = FindParent(handle);
            auto requestIt = requestMap.find(key);
            if (!parent || parent->request.source != key.source ||
                parent->request.txnId != key.txnId || requestIt == requestMap.end() ||
                requestIt->second != handle || FindRequest(key.source, key.txnId) != Find(handle))
                return false;
        }

        for (const auto& [key, handle] : dbidMap) {
            const Transaction* transaction = Find(handle);
            if (!transaction || transaction->request.source != key.source || transaction->dbid != key.txnId ||
                FindDBID(key.source, key.txnId) != transaction)
                return false;
        }

        for (const auto& [key, handle] : snoopMap) {
            const Transaction* transaction = Find(handle);
            if (!transaction || FindSnoop(key.source, key.txnId) != transaction)
                return false;
        }

        for (const auto& [key, handle] : memoryMap) {
            const Transaction* transaction = Find(handle);
            if (!transaction || FindMemory(key.source, key.txnId) != transaction)
                return false;
        }

        return true;
    }

    void Tracker::Clear() noexcept
    {
        requestMap.clear();
        dbidMap.clear();
        snoopMap.clear();
        memoryMap.clear();
        dataPullTransactions.clear();
        transactions.clear();
        nextHandle = 0;
    }

}
