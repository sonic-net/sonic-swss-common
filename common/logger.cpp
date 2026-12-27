#include "logger.h"

#include <algorithm>
#include <set>
#include <stdarg.h>
#include <stdio.h>
#include <syslog.h>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <stdexcept>
#include <memory>
#include <system_error>
#include "schema.h"
#include "select.h"
#include "dbconnector.h"
#include "subscriberstatetable.h"
#include "table.h"
#include "producerstatetable.h"

using namespace swss;

#define MUTEX std::lock_guard<std::mutex> _lock(getInstance().m_mutex);

void swss::err_exit(const char *fn, int ln, int e, const char *fmt, ...)
{
    va_list ap;
    char buff[1024];
    size_t len;

    va_start(ap, fmt);
    snprintf(buff, sizeof(buff), "%s::%d err(%d/%s): ", fn, ln, e, strerror(e));
    len = strlen(buff);
    vsnprintf(buff+len, sizeof(buff)-len, fmt, ap);
    va_end(ap);
    SWSS_LOG_ERROR("Aborting: %s", buff);
    abort();
}

Logger::~Logger()
{
    terminateSettingThread();
}

void Logger::terminateSettingThread()
{
    // can't be executed under mutex, since it can cause deadlock

    if (m_settingThread)
    {
        m_stopEvent->notify();

        m_settingThread->join();

        m_settingThread = nullptr;

        m_stopEvent = nullptr;
    }
}

void Logger::restartSettingThread()
{
    terminateSettingThread();

    m_stopEvent = std::make_unique<SelectableEvent>(0);

    m_settingThread.reset(new std::thread(&Logger::settingThread, this));
}

const Logger::PriorityStringMap Logger::priorityStringMap = {
    { "EMERG", SWSS_EMERG },
    { "ALERT", SWSS_ALERT },
    { "CRIT", SWSS_CRIT },
    { "ERROR", SWSS_ERROR },
    { "WARN", SWSS_WARN },
    { "NOTICE", SWSS_NOTICE },
    { "INFO", SWSS_INFO },
    { "DEBUG", SWSS_DEBUG }
};

void Logger::swssPrioNotify(const std::string& component, const std::string& prioStr)
{
    auto& logger = getInstance();

    auto it = priorityStringMap.find(prioStr);
    if (it == priorityStringMap.end())
    {
        SWSS_LOG_ERROR("Invalid loglevel. Setting to NOTICE. %s", prioStr.c_str());
        logger.m_minPrio = SWSS_NOTICE;
    }
    else
    {
        SWSS_LOG_DEBUG("Changing logger minPrio to %s", prioStr.c_str());
        logger.m_minPrio = it->second;
    }
}

const Logger::OutputStringMap Logger::outputStringMap = {
    { "SYSLOG", SWSS_SYSLOG },
    { "STDOUT", SWSS_STDOUT },
    { "STDERR", SWSS_STDERR }
};

void Logger::swssOutputNotify(const std::string& component, const std::string& outputStr)
{
    auto& logger = getInstance();

    auto it = outputStringMap.find(outputStr);
    if (it == outputStringMap.end())
    {
        SWSS_LOG_ERROR("Invalid logoutput. Setting to SYSLOG. %s", outputStr.c_str());
        logger.m_output = SWSS_SYSLOG;
    }
    else
    {
        logger.m_output = it->second;
    }
}

void Logger::linkToDbWithOutput(
        const std::string& dbName,
        const PriorityChangeNotify& prioNotify,
        const std::string& defPrio,
        const OutputChangeNotify& outputNotify,
        const std::string& defOutput,
        bool authenticate)
{
    auto& logger = getInstance();

    const Observer observer = { prioNotify, outputNotify, defPrio, defOutput, authenticate };
    logger.m_settingChangeObservers.set(dbName, observer);

    // Registration only reads CONFIG_DB, which the default account may do.
    DBConnector db("CONFIG_DB", 0);
    swss::Table table(&db, CFG_LOGGER_TABLE_NAME);
    SWSS_LOG_DEBUG("Component %s register to logger", dbName.c_str());

    // Held from the read to the publish, so a change the setting thread
    // applies meanwhile is either seen by the read or applied after it.
    std::lock_guard<std::mutex> lock(logger.m_settingMutex);

    // An absent field means the component's default, and it is not written back.
    std::string prio, output;
    if (!table.hget(dbName, DAEMON_LOGLEVEL, prio))
    {
        prio = defPrio;
    }
    if (!table.hget(dbName, DAEMON_LOGOUTPUT, output))
    {
        output = defOutput;
    }

    logger.m_currentPrios.set(dbName, prio);
    logger.m_currentOutputs.set(dbName, output);

    prioNotify(dbName, prio);
    outputNotify(dbName, output);

    publishSetting(observer, dbName, prio, output);
}

namespace {

typedef void (*NotifyFunction)(const std::string&, const std::string&);

template <typename Notify>
bool isNotify(const Notify& notify, NotifyFunction function)
{
    const NotifyFunction* target = notify.template target<NotifyFunction>();
    return target != nullptr && *target == function;
}

}

void Logger::publishSetting(const Observer& observer, const std::string& key, const std::string& prio, const std::string& output)
{
    // The caller holds m_settingMutex.
    bool& denied = getInstance().m_publishDenied[observer.authenticate];

    // An account Redis denied once is denied every publish, so stop trying.
    if (denied)
    {
        return;
    }

    // Publish what the built-in callbacks apply. A custom callback's result
    // is not visible here.
    std::string effectivePrio = prio;
    if (isNotify(observer.prioNotify, &Logger::swssPrioNotify)
            && priorityStringMap.find(prio) == priorityStringMap.end())
    {
        effectivePrio = priorityToString(SWSS_NOTICE);
    }
    std::string effectiveOutput = output;
    if (isNotify(observer.outputNotify, &Logger::swssOutputNotify)
            && outputStringMap.find(output) == outputStringMap.end())
    {
        effectiveOutput = outputToString(SWSS_SYSLOG);
    }

    // Best-effort: logging keeps working without STATE_DB. Publishes are
    // rare, so each opens its own connection: none is left open for a Redis
    // restart to break, and each authenticates as its own component asked.
    try
    {
        DBConnector stateDb("STATE_DB", 0, false, "", observer.authenticate);
        swss::Table(&stateDb, STATE_LOGGER_TABLE_NAME).set(key, {
            { DAEMON_LOGLEVEL, effectivePrio },
            { DAEMON_LOGOUTPUT, effectiveOutput } });
    }
    catch (const std::exception& e)
    {
        const auto* error = dynamic_cast<const std::system_error*>(&e);
        if (error && error->code() == std::errc::permission_denied)
        {
            denied = true;
            SWSS_LOG_WARN("Redis denied permission to publish log settings to STATE_DB. Using local settings.");
            return;
        }
        SWSS_LOG_WARN("Failed to publish %s log setting to STATE_DB: %s", key.c_str(), e.what());
    }
}

void Logger::linkToDb(const std::string& dbName, const PriorityChangeNotify& prioNotify,
                      const std::string& defPrio, bool authenticate)
{
    linkToDbWithOutput(dbName, prioNotify, defPrio, swssOutputNotify, "SYSLOG", authenticate);
}

void Logger::linkToDbNative(const std::string& dbName, const char * defPrio, bool authenticate)
{
    linkToDb(dbName, swssPrioNotify, defPrio, authenticate);

    getInstance().restartSettingThread();
}

void Logger::restartLogger()
{
    getInstance().restartSettingThread();
}

Logger& Logger::getInstance()
{
    static Logger m_logger;
    return m_logger;
}

void Logger::setMinPrio(Priority prio)
{
    getInstance().m_minPrio = prio;
}

Logger::Priority Logger::getMinPrio()
{
    return getInstance().m_minPrio;
}

void Logger::settingThread()
{
    Select select;
    DBConnector db("CONFIG_DB", 0);
    std::map<std::string, std::shared_ptr<SubscriberStateTable>> selectables;
    auto table = std::make_shared<SubscriberStateTable>(&db, CFG_LOGGER_TABLE_NAME);
    selectables.emplace(CFG_LOGGER_TABLE_NAME, table);
    select.addSelectable(table.get());
    select.addSelectable(m_stopEvent.get());

    // A row deleted while no setting thread was running produces no event,
    // so revert any registered component whose row is gone. Read after
    // subscribing, so a row that changes meanwhile is also seen as an event.
    std::vector<std::string> keys;
    swss::Table(&db, CFG_LOGGER_TABLE_NAME).getKeys(keys);
    std::set<std::string> present(keys.begin(), keys.end());
    for (const auto& observer : m_settingChangeObservers.getCopy())
    {
        const std::string& key = observer.first;
        if (present.find(key) == present.end())
        {
            applySetting(key, observer.second.defPrio, observer.second.defOutput);
        }
    }

    while (1)
    {

        Selectable *selectable = nullptr;

        /* TODO Resolve latency caused by timeout at initialization. */
        int ret = select.select(&selectable, 1000); // Timeout if there is no data in 1000 ms.

        if (ret == Select::ERROR)
        {
            SWSS_LOG_NOTICE("%s select error %s", __PRETTY_FUNCTION__, strerror(errno));
            continue;
        }

        if (ret == Select::TIMEOUT)
        {
            SWSS_LOG_DEBUG("%s select timeout", __PRETTY_FUNCTION__);
            continue;
        }

        if (selectable == m_stopEvent.get())
        {
            break;
        }

        KeyOpFieldsValuesTuple koValues;
        SubscriberStateTable *subscriberStateTable = NULL;
        subscriberStateTable = dynamic_cast<SubscriberStateTable *>(selectable);
        if (subscriberStateTable == NULL)
        {
            SWSS_LOG_ERROR("dynamic_cast returned NULL");
            break;
        }
        subscriberStateTable->pop(koValues);
        std::string key = kfvKey(koValues), op = kfvOp(koValues);

        if (!m_settingChangeObservers.contains(key))
        {
            continue;
        }

        // A field the row lacks, or a deleted row, means the default.
        const Observer observer = m_settingChangeObservers.get(key);
        std::string prio = observer.defPrio;
        std::string output = observer.defOutput;

        if (op == SET_COMMAND)
        {
            for (const auto& i : kfvFieldsValues(koValues))
            {
                if (fvField(i) == DAEMON_LOGLEVEL)
                {
                    prio = fvValue(i);
                }
                else if (fvField(i) == DAEMON_LOGOUTPUT)
                {
                    output = fvValue(i);
                }
            }
        }
        else if (op != DEL_COMMAND)
        {
            continue;
        }

        applySetting(key, prio, output);
    }
}

void Logger::applySetting(const std::string& key, const std::string& prio, const std::string& output)
{
    std::lock_guard<std::mutex> lock(m_settingMutex);
    const Observer observer = m_settingChangeObservers.get(key);
    bool changed = false;

    if (prio != m_currentPrios.get(key))
    {
        m_currentPrios.set(key, prio);
        observer.prioNotify(key, prio);
        changed = true;
    }

    if (output != m_currentOutputs.get(key))
    {
        m_currentOutputs.set(key, output);
        observer.outputNotify(key, output);
        changed = true;
    }

    if (changed)
    {
        publishSetting(observer, key, prio, output);
    }
}

void Logger::write(Priority prio, const char *fmt, ...)
{
    if (prio > m_minPrio)
        return;

    // TODO
    // + add thread id using std::thread::id this_id = std::this_thread::get_id();
    // + add timestmap with millisecond resolution
    va_list ap;
    va_start(ap, fmt);

    if (m_output == SWSS_SYSLOG)
    {
        vsyslog(prio, fmt, ap);
    }
    else
    {
        std::stringstream ss;
        ss << std::setw(6) << std::right << priorityToString(prio);
        ss << fmt << std::endl;

        MUTEX;

        if (m_output == SWSS_STDOUT)
        {
            vprintf(ss.str().c_str(), ap);
        }
        else
        {
            vfprintf(stderr, ss.str().c_str(), ap);
        }
    }

    va_end(ap);
}

void Logger::wthrow(Priority prio, const char *fmt, ...)
{
    char buffer[0x1000];

    va_list ap;
    va_start(ap, fmt);

    if (m_output == SWSS_SYSLOG)
    {
        vsyslog(prio, fmt, ap);
    }
    else
    {
        std::stringstream ss;
        ss << std::setw(6) << std::right << priorityToString(prio);
        ss << fmt << std::endl;

        MUTEX;

        if (m_output == SWSS_STDOUT)
        {
            vprintf(ss.str().c_str(), ap);
        }
        else
        {
            vfprintf(stderr, ss.str().c_str(), ap);
        }
    }

    va_end(ap);

    va_start(ap, fmt);
    vsnprintf(buffer, 0x1000, fmt, ap);
    va_end(ap);

    throw std::runtime_error(buffer);
}

std::string Logger::priorityToString(Logger::Priority prio)
{
    for (const auto& i : priorityStringMap)
    {
        if (i.second == prio)
        {
            return i.first;
        }
    }

    return "UNKNOWN";
}

std::string Logger::outputToString(Logger::Output output)
{
    for (const auto& i : outputStringMap)
    {
        if (i.second == output)
        {
            return i.first;
        }
    }

    return "UNKNOWN";
}

Logger::ScopeLogger::ScopeLogger(int line, const char *fun) : m_line(line), m_fun(fun)
{
    swss::Logger::getInstance().write(swss::Logger::SWSS_DEBUG, ":> %s: enter", m_fun);
}

Logger::ScopeLogger::~ScopeLogger()
{
    swss::Logger::getInstance().write(swss::Logger::SWSS_DEBUG, ":< %s: exit", m_fun);
}

Logger::ScopeTimer::ScopeTimer(int line, const char *fun, const char *fmt, ...) :
    m_line(line),
    m_fun(fun)
{
    char buffer[0x1000];

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buffer, 0x1000, fmt, ap);
    va_end(ap);

    m_msg = buffer;

    m_start = std::chrono::high_resolution_clock::now();
}

Logger::ScopeTimer::~ScopeTimer()
{
    auto end = std::chrono::high_resolution_clock::now();

    double duration = std::chrono::duration_cast<second_t>(end - m_start).count();

    Logger::getInstance().write(swss::Logger::SWSS_NOTICE, ":- %s: %s took %lf sec", m_fun, m_msg.c_str(), duration);
}
