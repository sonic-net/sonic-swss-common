#include <string>
#include <deque>
#include <limits>
#include <hiredis/hiredis.h>
#include <pthread.h>
#include "asyncdbupdater.h"
#include "dbconnector.h"
#include "redispipeline.h"
#include "redisselect.h"
#include "redisapi.h"
#include "table.h"

using namespace std;

namespace swss {

// Keys the writer thread takes from the queue and flushes to the DB at once.
constexpr size_t DB_UPDATE_BATCH_SIZE = 1024;

// Applies HSET fields on top of an operation's fields: fields already there
// take the new value in place, new fields are appended.
static void mergeFields(std::vector<FieldValueTuple> &fields, const std::vector<FieldValueTuple> &newFields)
{
    for (const auto &fv : newFields)
    {
        bool found = false;
        for (auto &field : fields)
        {
            if (fvField(field) == fvField(fv))
            {
                fvValue(field) = fvValue(fv);
                found = true;
            }
        }

        if (!found)
        {
            fields.push_back(fv);
        }
    }
}

// Folds a newer operation into the pending one of the same key, so that writing
// the result leaves the key as writing both, in order, would.
static void coalesce(std::shared_ptr<KeyOpFieldsValuesTuple> &pending, std::shared_ptr<KeyOpFieldsValuesTuple> pkco)
{
    if (kfvOp(*pkco) != HSET_COMMAND)
    {
        // SET and DEL do not depend on what the key held before.
        pending = std::move(pkco);
    }
    else if (kfvOp(*pending) == DEL_COMMAND)
    {
        // DEL then HSET leaves exactly the HSET's fields, which is a SET.
        pending = std::make_shared<KeyOpFieldsValuesTuple>(kfvKey(*pkco), SET_COMMAND, kfvFieldsValues(*pkco));
    }
    else
    {
        // HSET on top of a SET or HSET merges into it, and the op stays the same.
        // Merge into a copy, as the caller may still hold the pending one.
        auto merged = std::make_shared<KeyOpFieldsValuesTuple>(*pending);
        mergeFields(kfvFieldsValues(*merged), kfvFieldsValues(*pkco));
        pending = std::move(merged);
    }
}

AsyncDBUpdater::AsyncDBUpdater(DBConnector *db, const std::string &tableName)
    : m_db(db)
    , m_tableName(tableName)
{
    m_runThread = true;
    m_dbUpdateThread = std::make_shared<std::thread>(&AsyncDBUpdater::dbUpdateThread, this);

    SWSS_LOG_DEBUG("AsyncDBUpdater ctor tableName: %s", tableName.c_str());
}

AsyncDBUpdater::~AsyncDBUpdater()
{
    {
        std::lock_guard<std::mutex> lock(m_dbUpdateDataQueueMutex);
        m_runThread = false;
    }

    // notify db update thread exit
    m_dbUpdateDataNotifyCv.notify_all();
    m_dbUpdateThread->join();
    SWSS_LOG_DEBUG("AsyncDBUpdater dtor tableName: %s", m_tableName.c_str());
}

void AsyncDBUpdater::update(std::shared_ptr<KeyOpFieldsValuesTuple> pkco)
{
    const auto &op = kfvOp(*pkco);
    if (op != SET_COMMAND && op != HSET_COMMAND && op != DEL_COMMAND)
    {
        // It would not change the DB, so do not let it replace a pending op.
        SWSS_LOG_ERROR("db: %s, table: %s receive unknown operation: %s", m_db->getDbName().c_str(), m_tableName.c_str(), op.c_str());
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_dbUpdateDataQueueMutex);

        auto it = m_pendingOpByKey.find(kfvKey(*pkco));
        if (it == m_pendingOpByKey.end())
        {
            m_pendingOps.push_back(std::move(pkco));
            m_pendingOpByKey.emplace(kfvKey(*m_pendingOps.back()), std::prev(m_pendingOps.end()));
        }
        else
        {
            coalesce(*it->second, std::move(pkco));
        }
    }

    m_dbUpdateDataNotifyCv.notify_all();
}

void AsyncDBUpdater::dbUpdateThread()
{
    SWSS_LOG_ENTER();
    SWSS_LOG_NOTICE("dbUpdateThread begin");

    // Different schedule policy has different min priority 
    pthread_attr_t attr;
    int policy;
    pthread_attr_getschedpolicy(&attr, &policy);
    int min_priority = sched_get_priority_min(policy);
    // Use min priority will block poll thread 
    pthread_setschedprio(pthread_self(), min_priority + 1);

    // Follow same logic in ConsumerStateTable: every received data will write to 'table'.
    // The pipeline connects to the same endpoint as m_db and holds a whole
    // batch, which is flushed at once; a SET takes two commands.
    RedisPipeline pipeline(m_db, 2 * DB_UPDATE_BATCH_SIZE);
    Table table(&pipeline, m_tableName, true);
    std::vector<std::shared_ptr<KeyOpFieldsValuesTuple>> batch;

    while (true)
    {
        {
            std::unique_lock<std::mutex> lock(m_dbUpdateDataQueueMutex);

            // The previous batch, if any, has been flushed.
            m_inFlightCount = 0;
            m_dbUpdateDataNotifyCv.wait(lock, [this] { return !m_pendingOps.empty() || !m_runThread; });

            // Woken with nothing queued: the updater is being destroyed.
            if (m_pendingOps.empty())
            {
                SWSS_LOG_NOTICE("dbUpdateThread for table: %s is exiting", m_tableName.c_str());
                break;
            }

            if (!m_runThread)
            {
                SWSS_LOG_DEBUG("dbUpdateThread for table: %s still has %zu records that need to be sent before exiting", m_tableName.c_str(), m_pendingOps.size());
            }

            while (!m_pendingOps.empty() && batch.size() < DB_UPDATE_BATCH_SIZE)
            {
                batch.push_back(std::move(m_pendingOps.front()));
                m_pendingOps.pop_front();
                m_pendingOpByKey.erase(kfvKey(*batch.back()));
            }
            m_inFlightCount = batch.size();
        }

        for (const auto &pkco : batch)
        {
            const auto &kco = *pkco;

            if (kfvOp(kco) == SET_COMMAND)
            {
                // Delete entry before Table::set(), because Table::set() does not remove the no longer existed fields from entry.
                table.del(kfvKey(kco));
                table.set(kfvKey(kco), kfvFieldsValues(kco));
            }
            else if (kfvOp(kco) == HSET_COMMAND)
            {
                // Merge update only the provided fields, and leave the rest of the object intact.
                table.set(kfvKey(kco), kfvFieldsValues(kco));
            }
            else
            {
                // DEL_COMMAND: update() does not queue other ops.
                table.del(kfvKey(kco));
            }
        }

        table.flush();
        batch.clear();
    }

    SWSS_LOG_DEBUG("AsyncDBUpdater dbUpdateThread end: %s", m_tableName.c_str());
}

size_t AsyncDBUpdater::queueSize()
{
    // size() is not thread safe
    std::lock_guard<std::mutex> lock(m_dbUpdateDataQueueMutex);

    return m_pendingOps.size() + m_inFlightCount;
}

}
