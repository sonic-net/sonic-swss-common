#pragma once

#include <string>
#include <deque>
#include <list>
#include <unordered_map>
#include <condition_variable>
#include "dbconnector.h"
#include "table.h"

#define MQ_SIZE 100
#define MQ_MAX_RETRY 10
#define MQ_POLL_TIMEOUT (1000)

namespace swss {

class AsyncDBUpdater
{
public:
    AsyncDBUpdater(DBConnector *db, const std::string &tableName);
    ~AsyncDBUpdater();

    // Queues an operation for the DB. Pending operations are merged per key, so
    // the DB ends up as if every operation had been written in order.
    void update(std::shared_ptr<KeyOpFieldsValuesTuple> pkco);

    // Operations not written to the DB yet, including the batch being written.
    size_t queueSize();
private:
    typedef std::list<std::shared_ptr<KeyOpFieldsValuesTuple>> PendingOps;

    void dbUpdateThread();

    volatile bool m_runThread;

    std::shared_ptr<std::thread> m_dbUpdateThread;

    std::mutex m_dbUpdateDataQueueMutex;

    std::condition_variable m_dbUpdateDataNotifyCv;

    // At most one pending operation per key, in the order the keys arrived.
    PendingOps m_pendingOps;

    // Each key's operation in m_pendingOps.
    std::unordered_map<std::string, PendingOps::iterator> m_pendingOpByKey;

    // Operations taken by the writer thread and not flushed to the DB yet.
    size_t m_inFlightCount = 0;

    DBConnector *m_db;

    std::string m_tableName;
};

}
