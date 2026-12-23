#include "gtest/gtest.h"
#include "common/schema.h"
#include "common/countertable.h"
#include "common/redisreply.h"
#include <atomic>
#include <fstream>
#include <thread>
#include <nlohmann/json.hpp>

using namespace std;
using namespace swss;

#define COUNTER_TABLE   "COUNTERS"

static const vector<FieldValueTuple> port_name_map = {
    {"Ethernet0", "0x100000000001c"},
    {"Ethernet1", "0x100000000001d"}
};

static const vector<FieldValueTuple> gbport_name_map = {
    {"Ethernet0_system", "0x101010000000001"},
    {"Ethernet0_line",   "0x101010000000002"},
    {"Ethernet1_system", "0x101010000000003"},
    {"Ethernet1_line",   "0x101010000000004"}
};

static const vector<FieldValueTuple> port_stats = {
    {"SAI_PORT_STAT_IF_IN_ERRORS",      "1"},
    {"SAI_PORT_STAT_IF_OUT_ERRORS",     "1"},
    {"SAI_PORT_STAT_IF_IN_DISCARDS",    "1"},
    {"SAI_PORT_STAT_IF_OUT_DISCARDS",   "1"}
};

static const vector<FieldValueTuple> macsec_name_map = {
    {"Ethernet112:5254007b4c480001:0", "oid:0x5c0000000006cd"},
    {"Ethernet112:1285af1bc5740001:0", "oid:0x5c0000000006ce"}
};

static const vector<FieldValueTuple> gbmacsec_name_map = {
    {"Ethernet116:5254007b4c480001:1", "oid:0x5c0000000006da"},
    {"Ethernet116:7228df195aa40001:1", "oid:0x5c0000000006d9"}
};

static const vector<FieldValueTuple> macsec_stats = {
    {"SAI_MACSEC_SA_STAT_OCTETS_PROTECTED", "1"},
    {"SAI_MACSEC_SA_STAT_OCTETS_ENCRYPTED", "1"}
};

static void initCounterDB()
{
    DBConnector db("COUNTERS_DB", 0, true);
    Table table(&db, COUNTER_TABLE);
    for (auto kv: port_name_map)
    {
        db.hset(COUNTERS_PORT_NAME_MAP, kv.first, kv.second);
        table.set(kv.second, port_stats);
    }
    for (auto kv: macsec_name_map)
    {
        db.hset(COUNTERS_MACSEC_NAME_MAP, kv.first, kv.second);
        table.set(kv.second, macsec_stats);
    }

    DBConnector gbdb("GB_COUNTERS_DB", 0, true);
    Table gbtable(&gbdb, COUNTER_TABLE);
    for (auto kv: gbport_name_map)
    {
        gbdb.hset(COUNTERS_PORT_NAME_MAP, kv.first, kv.second);
        gbtable.set(kv.second, port_stats);
    }
    for (auto kv: gbmacsec_name_map)
    {
        gbdb.hset(COUNTERS_MACSEC_NAME_MAP, kv.first, kv.second);
        gbtable.set(kv.second, macsec_stats);
    }
}

static void deinitCounterDB()
{
    DBConnector db("COUNTERS_DB", 0, true);
    db.flushdb();

    DBConnector gbdb("GB_COUNTERS_DB", 0, true);
    gbdb.flushdb();
}

static void testPort(DBConnector &db, CounterTable &counterTable)
{
    bool ret;
    string port = "Ethernet0";
    string counterID = "SAI_PORT_STAT_IF_IN_ERRORS";
    string value;
    ret = counterTable.hget(PortCounter(), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "3");

    vector<FieldValueTuple>  values;
    ret = counterTable.get(PortCounter(), port, values);
    EXPECT_TRUE(ret);
    EXPECT_EQ(values.size(), port_stats.size());
    for (auto kv: values)
    {
        if (kv.first == "SAI_PORT_STAT_IF_IN_ERRORS" ||
            kv.first == "SAI_PORT_STAT_IF_IN_DISCARDS" ||
            kv.first == "SAI_PORT_STAT_IF_OUT_ERRORS" ||
            kv.first == "SAI_PORT_STAT_IF_OUT_DISCARDS")
        {
            EXPECT_EQ(kv.second, "3");
        }
    }

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::ASIC), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::SYSTEMSIDE), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::LINESIDE), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::LINESIDE), port, "NONE_ID", value);
    EXPECT_FALSE(ret);

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::LINESIDE), "abcd", counterID, value);
    EXPECT_FALSE(ret);

    // Enable key cache
    KeyCache<string> &cache = PortCounter::keyCacheInstance();
    cache.enable(counterTable);

    value.clear();
    ret = counterTable.hget(PortCounter(), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "3");

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::ASIC), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::SYSTEMSIDE), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    value.clear();
    ret = counterTable.hget(PortCounter(PortCounter::Mode::LINESIDE), port, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    cache.disable();
}

static void testMacsec(DBConnector &db, CounterTable &counterTable)
{
    bool ret;
    string macsecSA = macsec_name_map[0].first;
    string counterID = macsec_stats[0].first;

    string value;
    ret = counterTable.hget(MacsecCounter(), macsecSA, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    vector<FieldValueTuple>  values;
    ret = counterTable.get(MacsecCounter(), macsecSA, values);
    EXPECT_TRUE(ret);
    EXPECT_EQ(values.size(), macsec_stats.size());

    macsecSA = gbmacsec_name_map[0].first;
    value.clear();
    ret = counterTable.hget(MacsecCounter(), macsecSA, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    values.clear();
    ret = counterTable.get(MacsecCounter(), macsecSA, values);
    EXPECT_TRUE(ret);
    EXPECT_EQ(values.size(), macsec_stats.size());

    // Enable key cache
    KeyCache<Counter::KeyPair> &cache = MacsecCounter::keyCacheInstance();
    cache.enable(counterTable);

    value.clear();
    ret = counterTable.hget(MacsecCounter(), macsecSA, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    macsecSA = macsec_name_map[0].first;
    value.clear();
    ret = counterTable.hget(MacsecCounter(), macsecSA, counterID, value);
    EXPECT_TRUE(ret);
    EXPECT_EQ(value, "1");

    cache.disable();
}

TEST(Counter, basic)
{
    initCounterDB();

    DBConnector db("COUNTERS_DB", 0, true);
    CounterTable counterTable(&db);

    testPort(db, counterTable);
    testMacsec(db, counterTable);

    deinitCounterDB();
}

static long long totalConnections(DBConnector &db)
{
    RedisReply r(&db, "INFO stats", REDIS_REPLY_STRING);
    string info = r.getContext()->str;
    const string field = "total_connections_received:";
    auto pos = info.find(field);
    EXPECT_NE(pos, string::npos);
    return stoll(info.substr(pos + field.size()));
}

TEST(Counter, reusesConnections)
{
    initCounterDB();

    DBConnector db("COUNTERS_DB", 0, true);
    CounterTable counterTable(&db);

    auto before = totalConnections(db);
    for (int i = 0; i < 10; i++)
    {
        vector<FieldValueTuple> values;
        string value;
        EXPECT_TRUE(counterTable.get(PortCounter(), "Ethernet0", values));
        EXPECT_TRUE(counterTable.get(PortCounter(PortCounter::Mode::ASIC), "Ethernet0", values));
        EXPECT_TRUE(counterTable.get(PortCounter(PortCounter::Mode::LINESIDE), "Ethernet0", values));
        EXPECT_TRUE(counterTable.hget(PortCounter(), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value));
        EXPECT_TRUE(counterTable.hget(PortCounter(PortCounter::Mode::ASIC), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value));
        EXPECT_TRUE(counterTable.hget(PortCounter(PortCounter::Mode::SYSTEMSIDE), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value));
    }
    EXPECT_EQ(before, totalConnections(db));

    deinitCounterDB();
}

static void killConnection(DBConnector &admin, DBConnector *conn)
{
    RedisReply id(conn, "CLIENT ID", REDIS_REPLY_INTEGER);
    RedisReply r(&admin, "CLIENT KILL ID " + to_string(id.getContext()->integer), REDIS_REPLY_INTEGER);
    EXPECT_EQ(r.getContext()->integer, 1);
}

TEST(Counter, recoversDroppedConnection)
{
    initCounterDB();

    DBConnector db("COUNTERS_DB", 0, true);
    CounterTable counterTable(&db);
    DBConnector admin("COUNTERS_DB", 0, true);

    // With the port OID cache on, a read resolves its key without touching redis first.
    KeyCache<string> &cache = PortCounter::keyCacheInstance();
    cache.enable(counterTable);
    struct CacheGuard { KeyCache<string> &c; ~CacheGuard() { c.disable(); } } guard{cache};

    string value;
    vector<FieldValueTuple> values;
    EXPECT_TRUE(counterTable.hget(PortCounter(PortCounter::Mode::ASIC), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value));

    killConnection(admin, counterTable.getCountersDB().get());
    value.clear();
    EXPECT_NO_THROW(EXPECT_TRUE(counterTable.hget(PortCounter(PortCounter::Mode::ASIC), "Ethernet0",
                                                  "SAI_PORT_STAT_IF_IN_ERRORS", value)));
    EXPECT_EQ(value, "1");

    killConnection(admin, counterTable.getCountersDB().get());
    EXPECT_NO_THROW(EXPECT_TRUE(counterTable.get(PortCounter(PortCounter::Mode::ASIC), "Ethernet0", values)));
    EXPECT_EQ(values.size(), port_stats.size());

    killConnection(admin, counterTable.getGbcountersDB().get());
    value.clear();
    EXPECT_NO_THROW(EXPECT_TRUE(counterTable.hget(PortCounter(PortCounter::Mode::SYSTEMSIDE), "Ethernet0",
                                                  "SAI_PORT_STAT_IF_IN_ERRORS", value)));
    EXPECT_EQ(value, "1");

    // UNION reads of a gearbox port run the Lua script on the replaced connector.
    killConnection(admin, counterTable.getCountersDB().get());
    value.clear();
    EXPECT_NO_THROW(EXPECT_TRUE(counterTable.hget(PortCounter(), "Ethernet0",
                                                  "SAI_PORT_STAT_IF_IN_ERRORS", value)));
    EXPECT_EQ(value, "3");

    killConnection(admin, counterTable.getCountersDB().get());
    EXPECT_NO_THROW(EXPECT_TRUE(counterTable.get(PortCounter(), "Ethernet0", values)));
    EXPECT_EQ(values.size(), port_stats.size());

    deinitCounterDB();
}

static long long clientId(DBConnector *conn)
{
    RedisReply id(conn, "CLIENT ID", REDIS_REPLY_INTEGER);
    return id.getContext()->integer;
}

TEST(Counter, reconnectsOnlyFailedConnection)
{
    initCounterDB();

    DBConnector db("COUNTERS_DB", 0, true);
    CounterTable counterTable(&db);
    DBConnector admin("COUNTERS_DB", 0, true);

    KeyCache<string> &cache = PortCounter::keyCacheInstance();
    cache.enable(counterTable);
    struct CacheGuard { KeyCache<string> &c; ~CacheGuard() { c.disable(); } } guard{cache};

    string value;
    auto gbId = clientId(counterTable.getGbcountersDB().get());
    killConnection(admin, counterTable.getCountersDB().get());
    EXPECT_TRUE(counterTable.hget(PortCounter(PortCounter::Mode::ASIC), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value));
    EXPECT_EQ(gbId, clientId(counterTable.getGbcountersDB().get()));

    auto countersId = clientId(counterTable.getCountersDB().get());
    killConnection(admin, counterTable.getGbcountersDB().get());
    EXPECT_TRUE(counterTable.hget(PortCounter(PortCounter::Mode::SYSTEMSIDE), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value));
    EXPECT_EQ(countersId, clientId(counterTable.getCountersDB().get()));

    deinitCounterDB();
}

TEST(Counter, concurrentReadsShareTable)
{
    initCounterDB();

    DBConnector db("COUNTERS_DB", 0, true);
    CounterTable counterTable(&db);

    // With the cache on, every read goes straight to the shared connectors.
    KeyCache<string> &cache = PortCounter::keyCacheInstance();
    cache.enable(counterTable);
    struct CacheGuard { KeyCache<string> &c; ~CacheGuard() { c.disable(); } } guard{cache};

    const int threads = 4, reads = 500;
    std::atomic<int> ok{0};
    vector<std::thread> workers;
    for (int t = 0; t < threads; t++)
    {
        workers.emplace_back([&]() {
            for (int i = 0; i < reads; i++)
            {
                try
                {
                    string value;
                    vector<FieldValueTuple> values;
                    if (counterTable.hget(PortCounter(PortCounter::Mode::ASIC), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value) &&
                        value == "1" &&
                        counterTable.get(PortCounter(PortCounter::Mode::ASIC), "Ethernet1", values) &&
                        values.size() == port_stats.size())
                    {
                        ok++;
                    }
                }
                catch (const std::exception &)
                {
                }
            }
        });
    }
    for (auto &w : workers)
    {
        w.join();
    }
    EXPECT_EQ(ok, threads * reads);

    deinitCounterDB();
}

extern string existing_file;
extern string global_existing_file;

TEST(Counter, unionReadUsesCurrentSeparator)
{
    initCounterDB();

    DBConnector db("COUNTERS_DB", 0, true);
    CounterTable counterTable(&db);

    // Reinitialize the DB config with "|" as the counters separator and move the counters to match.
    nlohmann::json config;
    std::ifstream(existing_file) >> config;
    config["DATABASES"]["COUNTERS_DB"]["separator"] = "|";
    config["DATABASES"]["GB_COUNTERS_DB"]["separator"] = "|";
    const string pipeConfig = "/tmp/countertable_ut_pipe_separator.json";
    std::ofstream(pipeConfig) << config.dump();

    struct ConfigGuard {
        ~ConfigGuard()
        {
            SonicDBConfig::reset();
            SonicDBConfig::initialize(existing_file);
            SonicDBConfig::initializeGlobalConfig(global_existing_file);
        }
    } configGuard;
    SonicDBConfig::reset();
    SonicDBConfig::initialize(pipeConfig);

    auto moveKey = [](DBConnector &conn, const string &oid) {
        RedisReply r(&conn, "RENAME " COUNTER_TABLE ":" + oid + " " COUNTER_TABLE "|" + oid, REDIS_REPLY_STATUS);
    };
    DBConnector asicDb("COUNTERS_DB", 0, true);
    DBConnector gbDb("GB_COUNTERS_DB", 0, true);
    moveKey(asicDb, "0x100000000001c");
    moveKey(gbDb, "0x101010000000001");
    moveKey(gbDb, "0x101010000000002");

    string value;
    EXPECT_TRUE(counterTable.hget(PortCounter(), "Ethernet0", "SAI_PORT_STAT_IF_IN_ERRORS", value));
    EXPECT_EQ(value, "3");
    vector<FieldValueTuple> values;
    EXPECT_TRUE(counterTable.get(PortCounter(), "Ethernet0", values));
    EXPECT_EQ(values.size(), port_stats.size());

    deinitCounterDB();
}

TEST(Counter, luaTableMemberPointersResolve)
{
    // The connector-taking helpers must not overload get()/hget().
    auto read = &LuaTable::get;
    auto hread = &LuaTable::hget;
    EXPECT_NE(read, nullptr);
    EXPECT_NE(hread, nullptr);
}
