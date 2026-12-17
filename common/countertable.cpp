#include <hiredis/hiredis.h>
#include <system_error>

#include "common/logger.h"
#include "common/redisreply.h"
#include "common/rediscommand.h"
#include "common/redisapi.h"
#include <nlohmann/json.hpp>
#include "common/schema.h"
#include "common/countertable.h"

using namespace std;
using namespace swss;

const std::string Counter::defaultLuaScript = "return nil";

/*
 * Run on the connectors owned by CounterTable. Building a Table or LuaTable per call
 * opens and closes a new redis connection each time, which on TCP leaves a socket in
 * TIME_WAIT per lookup and can exhaust the local port range.
 */
static string stripSpecialSym(const string &key)
{
    // Same as Table::stripSpecialSym(), to keep the results identical to Table::get()/hget().
    size_t pos = key.find('@');
    return (pos != string::npos) ? key.substr(0, pos) : key;
}

static bool counterGet(DBConnector *db, const string &key, vector<FieldValueTuple> &values)
{
    RedisCommand hgetall_key;
    hgetall_key.format("HGETALL %s", key.c_str());
    RedisReply r(db, hgetall_key, REDIS_REPLY_ARRAY);
    redisReply *reply = r.getContext();
    values.clear();

    if (!reply->elements)
        return false;

    if (reply->elements & 1)
        throw system_error(make_error_code(errc::address_not_available),
                           "Unable to connect netlink socket");

    for (unsigned int i = 0; i < reply->elements; i += 2)
    {
        values.emplace_back(stripSpecialSym(reply->element[i]->str),
                            string(reply->element[i + 1]->str, reply->element[i + 1]->len));
    }

    return true;
}

static bool counterHget(DBConnector *db, const string &key, const string &field, string &value)
{
    RedisCommand hget_entry;
    hget_entry.format("HGET %s %s", key.c_str(), field.c_str());
    RedisReply r(db, hget_entry);
    redisReply *reply = r.getContext();

    if (reply->type == REDIS_REPLY_NIL)
    {
        value.clear();
        return false;
    }

    if (reply->type != REDIS_REPLY_STRING)
        throw system_error(make_error_code(errc::io_error),
                "Got unexpected reply type");

    value = stripSpecialSym(reply->str);

    return true;
}

/*
 * Port counter type
 */
unique_ptr<KeyCache<string>> PortCounter::keyCachePtr = nullptr;

PortCounter::PortCounter(PortCounter::Mode mode)
    : m_mode(mode)
{
    m_luaScript = loadLuaScript("portcounter.lua");
}

const std::string&
PortCounter::getLuaScript() const
{
    return m_luaScript;
}

bool
PortCounter::usingLuaTable(const CounterTable& t, const std::string &name) const
{
    // Use LuaTable if and only if it is in UNION mode and has gearbox part.
    // That name map exists means the port has gearbox port part in PHY chip.
    return m_mode == Mode::UNION &&
           t.getGbcountersDB()->hget(COUNTERS_PORT_NAME_MAP, name + "_line");
}

std::vector<std::string>
PortCounter::getLuaKeys(const CounterTable& t, const std::string &name) const
{
    if (m_mode != Mode::UNION)
        return {};

    KeyCache<string> &cache = keyCacheInstance();
    if (cache.enabled())
    {
        try {
            return {cache.at(name), cache.at(name + "_system"), cache.at(name + "_line")};
        }
        catch (const std::out_of_range&) {
            return {};
        }
    }

    auto oidLinesidePtr = t.getGbcountersDB()->hget(COUNTERS_PORT_NAME_MAP, name + "_line");
    auto oidSystemsidePtr = t.getGbcountersDB()->hget(COUNTERS_PORT_NAME_MAP, name + "_system");
    auto oidAsicPtr = t.getCountersDB()->hget(COUNTERS_PORT_NAME_MAP, name);

    if (oidAsicPtr && oidSystemsidePtr && oidLinesidePtr)
    {
        return {*oidAsicPtr, *oidSystemsidePtr, *oidLinesidePtr};
    }

    return {};
}

Counter::KeyPair
PortCounter::getKey(const CounterTable& t, const std::string &name) const
{
    int dbId = COUNTERS_DB;
    string portName = name;
    if (m_mode != Mode::ASIC && m_mode != Mode::UNION)
    {
        dbId = GB_COUNTERS_DB;
        if (m_mode == Mode::SYSTEMSIDE)
        {
            portName = name + "_system";
        }
        else
        {
            portName = name + "_line";
        }
    }

    KeyCache<string> &cache = keyCacheInstance();
    if (cache.enabled())
    {
        try {
            return {dbId, cache.at(portName)};
        }
        catch (const std::out_of_range&) {
            return {-1, ""};
        }
    }

    shared_ptr<std::string> oidPtr = nullptr;
    if (m_mode == Mode::ASIC || m_mode == Mode::UNION)
    {
        oidPtr = t.getCountersDB()->hget(COUNTERS_PORT_NAME_MAP, portName);
    }
    else
    {
        oidPtr = t.getGbcountersDB()->hget(COUNTERS_PORT_NAME_MAP, portName);
    }

    if (oidPtr == nullptr)
        return {-1, ""};
    return {dbId, *oidPtr};
}

KeyCache<string>&
PortCounter::keyCacheInstance(void)
{
    if (keyCachePtr == nullptr)
    {
        keyCachePtr.reset(new KeyCache<string>(PortCounter::cachingKey));
    }
    return *keyCachePtr;
}

void PortCounter::cachingKey(const CounterTable& t)
{
    auto fvs = t.getCountersDB()->hgetall(COUNTERS_PORT_NAME_MAP);
    keyCachePtr->insert(fvs.begin(), fvs.end());

    fvs = t.getGbcountersDB()->hgetall(COUNTERS_PORT_NAME_MAP);
    keyCachePtr->insert(fvs.begin(), fvs.end());
}

/*
 * MACSEC counter type
 */
unique_ptr<KeyCache<Counter::KeyPair>> MacsecCounter::keyCachePtr = nullptr;

Counter::KeyPair
MacsecCounter::getKey(const CounterTable& t, const std::string &name) const
{
    KeyCache<Counter::KeyPair> &cache = keyCacheInstance();
    if (cache.enabled())
    {
        try {
            return cache.at(name);
        }
        catch (const std::out_of_range&) {
            return {-1, ""};
        }
    }

    int dbId = COUNTERS_DB;
    auto oidPtr = t.getCountersDB()->hget(COUNTERS_MACSEC_NAME_MAP, name);

    if (oidPtr == nullptr)
    {
        dbId = GB_COUNTERS_DB;
        oidPtr = t.getGbcountersDB()->hget(COUNTERS_MACSEC_NAME_MAP, name);
    }

    if (oidPtr == nullptr)
        return {-1, ""};
    return {dbId, *oidPtr};
}

KeyCache<Counter::KeyPair>&
MacsecCounter::keyCacheInstance(void)
{
    if (keyCachePtr == nullptr)
    {
        keyCachePtr.reset(new KeyCache<Counter::KeyPair>(MacsecCounter::cachingKey));
    }
    return *keyCachePtr;
}

void MacsecCounter::cachingKey(const CounterTable& t)
{
    auto fvs = t.getCountersDB()->hgetall(COUNTERS_MACSEC_NAME_MAP);
    for (auto fv: fvs)
    {
        keyCachePtr->insert(fv.first, Counter::KeyPair(COUNTERS_DB, fv.second));
    }

    fvs = t.getGbcountersDB()->hgetall(COUNTERS_MACSEC_NAME_MAP);
    for (auto fv: fvs)
    {
        keyCachePtr->insert(fv.first, Counter::KeyPair(GB_COUNTERS_DB, fv.second));
    }
}

CounterTable::CounterTable(const DBConnector *db, const string &tableName)
    : TableBase(tableName, SonicDBConfig::getSeparator(db))
{
    connect(*db);
}

bool CounterTable::get(const Counter &counter, const std::string &name, std::vector<FieldValueTuple> &values)
{
    try
    {
        return getOnce(counter, name, values);
    }
    catch (const RedisError &e)
    {
        SWSS_LOG_NOTICE("CounterTable redis connection failed (%s), reconnecting", e.what());
        connect(*m_countersDB);
        return getOnce(counter, name, values);
    }
}

bool CounterTable::hget(const Counter &counter, const std::string &name, const std::string &field, std::string &value)
{
    try
    {
        return hgetOnce(counter, name, field, value);
    }
    catch (const RedisError &e)
    {
        SWSS_LOG_NOTICE("CounterTable redis connection failed (%s), reconnecting", e.what());
        connect(*m_countersDB);
        return hgetOnce(counter, name, field, value);
    }
}

// Also used after a transport error: hiredis cannot reuse a failed context.
void CounterTable::connect(const DBConnector &db)
{
    unique_ptr<DBConnector> counters(db.newConnector(0));
    unique_ptr<DBConnector> gbcounters(new DBConnector(GB_COUNTERS_DB, *counters));
    m_countersDB = std::move(counters);
    m_gbcountersDB = std::move(gbcounters);
}

bool CounterTable::getOnce(const Counter &counter, const std::string &name, std::vector<FieldValueTuple> &values)
{
    if (counter.usingLuaTable(*this, name))
    {
        return LuaTable::get(m_countersDB.get(), *this, counter.getLuaScript(), {},
                             counter.getLuaKeys(*this, name), values);
    }
    else
    {
        auto keyPair = counter.getKey(*this, name);
        if (keyPair.second.empty())
        {
            values.clear();
            return false;
        }

        DBConnector *db = (keyPair.first == GB_COUNTERS_DB) ? m_gbcountersDB.get() : m_countersDB.get();
        return counterGet(db, getTableName() + SonicDBConfig::getSeparator(db) + keyPair.second, values);
    }
}


bool CounterTable::hgetOnce(const Counter &counter, const std::string &name, const std::string &field, std::string &value)
{
    if (counter.usingLuaTable(*this, name))
    {
        return LuaTable::hget(m_countersDB.get(), *this, counter.getLuaScript(), {},
                              counter.getLuaKeys(*this, name), field, value);
    }
    else
    {
        auto keyPair = counter.getKey(*this, name);
        if (keyPair.second.empty())
        {
            value.clear();
            return false;
        }

        DBConnector *db = (keyPair.first == GB_COUNTERS_DB) ? m_gbcountersDB.get() : m_countersDB.get();
        return counterHget(db, getTableName() + SonicDBConfig::getSeparator(db) + keyPair.second, field, value);
    }
}
