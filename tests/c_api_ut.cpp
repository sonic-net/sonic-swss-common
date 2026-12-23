#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <unistd.h>
#include <vector>

#include "common/c-api/consumerstatetable.h"
#include "common/c-api/configdbconnector.h"
#include "common/c-api/dbconnector.h"
#include "common/c-api/events.h"
#include "common/c-api/producerstatetable.h"
#include "common/c-api/result.h"
#include "common/c-api/subscriberstatetable.h"
#include "common/c-api/table.h"
#include "common/c-api/util.h"
#include "common/c-api/zmqclient.h"
#include "common/c-api/zmqconsumerstatetable.h"
#include "common/c-api/zmqproducerstatetable.h"
#include "common/c-api/zmqserver.h"
#include "common/c-api/logger.h"
#include "common/select.h"
#include "common/subscriberstatetable.h"
#include "gtest/gtest.h"

using namespace std;
using namespace swss;

static char LOG_LEVEL_FOR_TEST[32] = "";
static char LOG_OUTPUT_FOR_TEST[32] = "";
static const char* LOG_NAME_FOR_TEST = "test";

static void clearDB() {
    DBConnector db("TEST_DB", 0, true);
    RedisReply r(&db, "FLUSHALL", REDIS_REPLY_STATUS);
    r.checkStatusOK();
}

static void sortKfvs(vector<KeyOpFieldsValuesTuple> &kfvs) {
    sort(kfvs.begin(), kfvs.end(),
         [](const KeyOpFieldsValuesTuple &a, const KeyOpFieldsValuesTuple &b) {
             return kfvKey(a) < kfvKey(b);
         });

    for (auto &kfv : kfvs) {
        auto &fvs = kfvFieldsValues(kfv);
        sort(fvs.begin(), fvs.end(),
             [](const pair<string, string> &a, const pair<string, string> &b) {
                 return a.first < b.first;
             });
    }
}

#define free(x) std::free(const_cast<void *>(reinterpret_cast<const void *>(x)));

static void freeFieldValuesArray(SWSSFieldValueArray arr) {
    for (uint64_t i = 0; i < arr.len; i++) {
        free(arr.data[i].field);
        SWSSString_free(arr.data[i].value);
    }
    SWSSFieldValueArray_free(arr);
}

static void freeKeyOpFieldValuesArray(SWSSKeyOpFieldValuesArray arr) {
    for (uint64_t i = 0; i < arr.len; i++) {
        free(arr.data[i].key);
        freeFieldValuesArray(arr.data[i].fieldValues);
    }
    SWSSKeyOpFieldValuesArray_free(arr);
}

static void freeConfigMap(SWSSConfigMap config) {
    SWSSConfigMap_free(config);
}

struct SWSSStringManager {
    vector<SWSSString> m_strings;
    bool use_c_str = false;

    SWSSString makeString(const char *c_str) {
        use_c_str = !use_c_str;

        SWSSString s;
        if (use_c_str) {
            s = SWSSString_new_c_str(c_str);
        } else {
            s = SWSSString_new(c_str, strlen(c_str));
        }
        m_strings.push_back(s);
        return s;
    }

    SWSSStrRef makeStrRef(const char *c_str) {
        return (SWSSStrRef)makeString(c_str);
    }

    ~SWSSStringManager() {
        for (SWSSString s : m_strings)
            SWSSString_free(s);
    }
};

TEST(c_api, StrdupFailureThrows) {
    EXPECT_THROW(checkedStrdup("field", [](const char *) -> char * { return nullptr; }), bad_alloc);
}

TEST(c_api, FieldValueArrayCleansUpAfterConversionThrows) {
    struct FieldName {
        const char *name;
        bool throw_on_access;

        const char *c_str() const {
            if (throw_on_access)
                throw runtime_error("injected field-name conversion failure");
            return name;
        }
    };
    struct FieldValue {
        FieldName first;
        string second;
    };

    vector<FieldValue> values = {
        {{"field1", false}, "value1"},
        {{"field2", true}, "value2"},
    };
    // The first tuple owns both allocations when the second field name throws.
    EXPECT_THROW(makeFieldValueArray(std::move(values)), runtime_error);
}

TEST(c_api, KeyOpFieldValuesArrayCleansUpAfterConversionThrows) {
    vector<KeyOpFieldsValuesTuple> values = {
        {"key1", SET_COMMAND, {{"field1", "value1"}}},
        {"key2", "INVALID_OPERATION", {}},
    };
    // The invalid second operation throws after the first entry has been built.
    EXPECT_THROW(makeKeyOpFieldValuesArray(std::move(values)), runtime_error);
}

TEST(c_api, ConfigDBConnector) {
    clearDB();
    SWSSStringManager sm;

    // Test ConfigDBConnector creation
    SWSSConfigDBConnector configDb;
    SWSSConfigDBConnector_new(1, "", &configDb);

    // Test connect
    SWSSConfigDBConnector_connect(configDb, 0, 0);

    // Test set_entry
    SWSSFieldValueTuple data[2] = {
        {.field = "field1", .value = sm.makeString("value1")},
        {.field = "field2", .value = sm.makeString("value2")}
    };
    SWSSFieldValueArray fvs = {.len = 2, .data = data};
    SWSSConfigDBConnector_set_entry(configDb, "TEST_TABLE", "test_key", &fvs);

    // Test get_entry
    SWSSFieldValueArray entry;
    SWSSConfigDBConnector_get_entry(configDb, "TEST_TABLE", "test_key", &entry);
    ASSERT_EQ(entry.len, 2);
    // Verify the entries are correct (note: order may vary)
    bool found_field1 = false, found_field2 = false;
    for (uint64_t i = 0; i < entry.len; i++) {
        if (strcmp(entry.data[i].field, "field1") == 0) {
            EXPECT_STREQ(SWSSStrRef_c_str((SWSSStrRef)entry.data[i].value), "value1");
            found_field1 = true;
        } else if (strcmp(entry.data[i].field, "field2") == 0) {
            EXPECT_STREQ(SWSSStrRef_c_str((SWSSStrRef)entry.data[i].value), "value2");
            found_field2 = true;
        }
    }
    EXPECT_TRUE(found_field1);
    EXPECT_TRUE(found_field2);
    freeFieldValuesArray(entry);

    // Test get_keys
    SWSSStringArray keys;
    SWSSConfigDBConnector_get_keys(configDb, "TEST_TABLE", 1, &keys);
    ASSERT_EQ(keys.len, 1);
    EXPECT_STREQ(keys.data[0], "test_key");
    for (uint64_t i = 0; i < keys.len; i++) {
        free(keys.data[i]);
    }
    SWSSStringArray_free(keys);

    // Test get_table
    SWSSKeyOpFieldValuesArray table;
    SWSSConfigDBConnector_get_table(configDb, "TEST_TABLE", &table);
    ASSERT_EQ(table.len, 1);
    EXPECT_STREQ(table.data[0].key, "test_key");
    ASSERT_EQ(table.data[0].fieldValues.len, 2);
    freeKeyOpFieldValuesArray(table);

    // Test mod_entry (add another field)
    SWSSFieldValueTuple mod_data[1] = {
        {.field = "field3", .value = sm.makeString("value3")}
    };
    SWSSFieldValueArray mod_fvs = {.len = 1, .data = mod_data};
    SWSSConfigDBConnector_mod_entry(configDb, "TEST_TABLE", "test_key", &mod_fvs);

    // Verify mod_entry worked
    SWSSConfigDBConnector_get_entry(configDb, "TEST_TABLE", "test_key", &entry);
    EXPECT_EQ(entry.len, 3); // Should now have 3 fields
    freeFieldValuesArray(entry);

    // Test get_redis_client and flush_db
    SWSSDBConnector redisClient;
    SWSSConfigDBConnector_get_redis_client(configDb, "CONFIG_DB", &redisClient);
    int8_t flushStatus;
    SWSSDBConnector_flushdb(redisClient, &flushStatus);
    EXPECT_TRUE(flushStatus);

    // Add some test data for get_config
    SWSSConfigDBConnector_set_entry(configDb, "TABLE1", "key1", &fvs);
    SWSSFieldValueTuple single_data[1] = {
        {.field = "single_field", .value = sm.makeString("single_value")}
    };
    SWSSFieldValueArray single_fvs = {.len = 1, .data = single_data};
    SWSSConfigDBConnector_set_entry(configDb, "TABLE2", "key2", &single_fvs);

    // Test get_config
    SWSSConfigMap config;
    SWSSConfigDBConnector_get_config(configDb, &config);

    // Should have at least the tables we just created
    EXPECT_GE(config.len, 2);

    bool found_table1 = false, found_table2 = false;
    for (uint64_t i = 0; i < config.len; i++) {
        if (strcmp(config.data[i].table_name, "TABLE1") == 0) {
            found_table1 = true;
            ASSERT_EQ(config.data[i].entries.len, 1);
            EXPECT_STREQ(config.data[i].entries.data[0].key, "key1");
            EXPECT_EQ(config.data[i].entries.data[0].fieldValues.len, 2);
        } else if (strcmp(config.data[i].table_name, "TABLE2") == 0) {
            found_table2 = true;
            ASSERT_EQ(config.data[i].entries.len, 1);
            EXPECT_STREQ(config.data[i].entries.data[0].key, "key2");
            EXPECT_EQ(config.data[i].entries.data[0].fieldValues.len, 1);
        }
    }
    EXPECT_TRUE(found_table1);
    EXPECT_TRUE(found_table2);
    freeConfigMap(config);

    // Test delete_table
    SWSSConfigDBConnector_delete_table(configDb, "TABLE1");
    SWSSConfigDBConnector_get_keys(configDb, "TABLE1", 0, &keys);
    EXPECT_EQ(keys.len, 0); // Should be empty after deletion
    SWSSStringArray_free(keys);

    // Clean up
    SWSSConfigDBConnector_free(configDb);
}

TEST(c_api, ConfigDBPipeConnectorGetConfig) {
    clearDB();
    SWSSStringManager sm;

    SWSSConfigDBConnector writer;
    ASSERT_EQ(SWSSConfigDBConnector_new(1, "", &writer).exception, SWSSException_None);
    ASSERT_EQ(SWSSConfigDBConnector_connect(writer, 0, 0).exception, SWSSException_None);

    SWSSFieldValueTuple data[] = {
        {.field = "field1", .value = sm.makeString("value1")},
        {.field = "field2", .value = sm.makeString("value2")},
    };
    SWSSFieldValueArray fields = {.len = 2, .data = data};
    ASSERT_EQ(SWSSConfigDBConnector_set_entry(writer, "PIPE_READ_TEST", "row1", &fields).exception,
              SWSSException_None);

    SWSSConfigDBPipeConnector pipe;
    ASSERT_EQ(SWSSConfigDBPipeConnector_new(1, "", &pipe).exception, SWSSException_None);
    ASSERT_EQ(SWSSConfigDBPipeConnector_connect(pipe, 0, 0).exception, SWSSException_None);

    SWSSConfigMap config;
    ASSERT_EQ(SWSSConfigDBPipeConnector_get_config(pipe, &config).exception, SWSSException_None);

    bool found = false;
    for (uint64_t i = 0; i < config.len; ++i) {
        if (strcmp(config.data[i].table_name, "PIPE_READ_TEST") != 0) {
            continue;
        }
        found = true;
        ASSERT_EQ(config.data[i].entries.len, 1);
        EXPECT_STREQ(config.data[i].entries.data[0].key, "row1");
        EXPECT_EQ(config.data[i].entries.data[0].fieldValues.len, 2);
    }
    EXPECT_TRUE(found);

    freeConfigMap(config);
    SWSSConfigDBPipeConnector_free(pipe);
    SWSSConfigDBConnector_free(writer);
}

void logLevelNotify(const char* component, const char* prioStr)
{
    if (strcmp(component, LOG_NAME_FOR_TEST) != 0)
        return;
    strncpy(LOG_LEVEL_FOR_TEST, prioStr, sizeof(LOG_LEVEL_FOR_TEST)-1);
}

void logOutputNotify(const char* component, const char* outputStr)
{
    if (strcmp(component, LOG_NAME_FOR_TEST) != 0)
        return;
    strncpy(LOG_OUTPUT_FOR_TEST, outputStr, sizeof(LOG_OUTPUT_FOR_TEST)-1);
}

TEST(c_api, DBConnector) {
    clearDB();
    SWSSStringManager sm;

    SWSSDBConnector db;
    SWSSDBConnector_new_named("TEST_DB", 1000, true, &db);

    SWSSString val;
    SWSSDBConnector_get(db, "mykey", &val);
    EXPECT_EQ(val, nullptr);

    int8_t exists;
    SWSSDBConnector_exists(db, "mykey", &exists);
    EXPECT_FALSE(exists);

    SWSSDBConnector_set(db, "mykey", sm.makeStrRef("myval"));
    SWSSDBConnector_get(db, "mykey", &val);
    EXPECT_STREQ(SWSSStrRef_c_str((SWSSStrRef)val), "myval");
    SWSSString_free(val);

    // test new_keyed - empty containerName and netns should be identical to new_named
    SWSSDBConnector_new_keyed("TEST_DB", 1000, true, "", "", &db);
    SWSSDBConnector_get(db, "mykey", &val);
    EXPECT_STREQ(SWSSStrRef_c_str((SWSSStrRef)val), "myval");
    SWSSString_free(val);

    SWSSDBConnector_exists(db, "mykey", &exists);
    EXPECT_TRUE(exists);

    int8_t status;
    SWSSDBConnector_del(db, "mykey", &status);
    EXPECT_TRUE(status);

    SWSSDBConnector_del(db, "mykey", &status);
    EXPECT_FALSE(status);

    SWSSDBConnector_hget(db, "mykey", "myfield", &val);
    EXPECT_EQ(val, nullptr);

    SWSSDBConnector_hexists(db, "mykey", "myfield", &exists);
    EXPECT_FALSE(exists);

    SWSSDBConnector_hset(db, "mykey", "myfield", sm.makeStrRef("myval"));
    SWSSDBConnector_hget(db, "mykey", "myfield", &val);
    EXPECT_STREQ(SWSSStrRef_c_str((SWSSStrRef)val), "myval");
    SWSSString_free(val);

    SWSSDBConnector_hexists(db, "mykey", "myfield", &exists);
    EXPECT_TRUE(exists);

    SWSSDBConnector_hget(db, "mykey", "notmyfield", &val);
    EXPECT_EQ(val, nullptr);

    SWSSDBConnector_hexists(db, "mykey", "notmyfield", &exists);
    EXPECT_FALSE(exists);

    SWSSDBConnector_hdel(db, "mykey", "myfield", &status);
    EXPECT_TRUE(status);

    SWSSDBConnector_hdel(db, "mykey", "myfield", &status);
    EXPECT_FALSE(status);

    SWSSDBConnector_flushdb(db, &status);
    EXPECT_TRUE(status);

    SWSSDBConnector_free(db);
}

TEST(c_api, Table) {
    clearDB();
    SWSSStringManager sm;

    SWSSDBConnector db;
    SWSSDBConnector_new_named("TEST_DB", 1000, true, &db);
    SWSSTable tbl;
    SWSSTable_new(db, "mytable", &tbl);

    SWSSFieldValueArray fvs;
    SWSSString ss;
    int8_t exists;
    SWSSTable_get(tbl, "mykey", &fvs, &exists);
    EXPECT_FALSE(exists);
    SWSSTable_hget(tbl, "mykey", "myfield", &ss, &exists);
    EXPECT_FALSE(exists);

    SWSSStringArray keys;
    SWSSTable_getKeys(tbl, &keys);
    EXPECT_EQ(keys.len, 0);
    SWSSStringArray_free(keys);

    SWSSTable_hset(tbl, "mykey", "myfield", sm.makeStrRef("myvalue"));
    SWSSTable_getKeys(tbl, &keys);
    ASSERT_EQ(keys.len, 1);
    EXPECT_STREQ(keys.data[0], "mykey");
    free(keys.data[0]);
    SWSSStringArray_free(keys);

    SWSSTable_hget(tbl, "mykey", "myfield", &ss, &exists);
    ASSERT_TRUE(exists);
    EXPECT_STREQ(SWSSStrRef_c_str((SWSSStrRef)ss), "myvalue");
    SWSSString_free(ss);

    SWSSTable_hdel(tbl, "mykey", "myfield");
    SWSSTable_hget(tbl, "mykey", "myfield", &ss, &exists);
    EXPECT_FALSE(exists);

    SWSSFieldValueTuple data[2] = {{.field = "myfield1", .value = sm.makeString("myvalue1")},
                                   {.field = "myfield2", .value = sm.makeString("myvalue2")}};
    fvs.len = 2;
    fvs.data = data;
    SWSSTable_set(tbl, "mykey", fvs);

    SWSSTable_get(tbl, "mykey", &fvs, &exists);
    ASSERT_TRUE(exists);
    ASSERT_EQ(fvs.len, 2);
    EXPECT_STREQ(data[0].field, fvs.data[0].field);
    EXPECT_STREQ(data[1].field, fvs.data[1].field);
    freeFieldValuesArray(fvs);

    SWSSTable_del(tbl, "mykey");
    SWSSTable_getKeys(tbl, &keys);
    EXPECT_EQ(keys.len, 0);
    SWSSStringArray_free(keys);

    SWSSTable_free(tbl);
    SWSSDBConnector_free(db);
}

TEST(c_api, ConsumerProducerStateTables) {
    clearDB();
    SWSSStringManager sm;

    SWSSDBConnector db;
    SWSSDBConnector_new_named("TEST_DB", 1000, true, &db);
    SWSSProducerStateTable pst;
    SWSSProducerStateTable_new(db, "mytable", &pst);
    SWSSConsumerStateTable cst;
    SWSSConsumerStateTable_new(db, "mytable", nullptr, nullptr, &cst);

    int32_t fd;
    SWSSConsumerStateTable_getFd(cst, &fd);

    SWSSKeyOpFieldValuesArray arr;
    SWSSConsumerStateTable_pops(cst, &arr);
    ASSERT_EQ(arr.len, 0);
    freeKeyOpFieldValuesArray(arr);

    SWSSFieldValueTuple data[2] = {{.field = "myfield1", .value = sm.makeString("myvalue1")},
                                   {.field = "myfield2", .value = sm.makeString("myvalue2")}};
    SWSSFieldValueArray values = {
        .len = 2,
        .data = data,
    };
    SWSSProducerStateTable_set(pst, "mykey1", values);

    data[0] = {.field = "myfield3", .value = sm.makeString("myvalue3")};
    values.len = 1;
    SWSSProducerStateTable_set(pst, "mykey2", values);

    SWSSSelectResult result;
    SWSSConsumerStateTable_readData(cst, 300, true, &result);
    SWSSConsumerStateTable_pops(cst, &arr);
    vector<KeyOpFieldsValuesTuple> kfvs = takeKeyOpFieldValuesArray(arr);
    sortKfvs(kfvs);
    freeKeyOpFieldValuesArray(arr);

    ASSERT_EQ(kfvs.size(), 2);
    EXPECT_EQ(kfvKey(kfvs[0]), "mykey1");
    EXPECT_EQ(kfvOp(kfvs[0]), "SET");
    vector<pair<string, string>> &fieldValues0 = kfvFieldsValues(kfvs[0]);
    ASSERT_EQ(fieldValues0.size(), 2);
    EXPECT_EQ(fieldValues0[0].first, "myfield1");
    EXPECT_EQ(fieldValues0[0].second, "myvalue1");
    EXPECT_EQ(fieldValues0[1].first, "myfield2");
    EXPECT_EQ(fieldValues0[1].second, "myvalue2");

    EXPECT_EQ(kfvKey(kfvs[1]), "mykey2");
    EXPECT_EQ(kfvOp(kfvs[1]), "SET");
    vector<pair<string, string>> &fieldValues1 = kfvFieldsValues(kfvs[1]);
    ASSERT_EQ(fieldValues1.size(), 1);
    EXPECT_EQ(fieldValues1[0].first, "myfield3");
    EXPECT_EQ(fieldValues1[0].second, "myvalue3");

    SWSSConsumerStateTable_pops(cst, &arr);
    EXPECT_EQ(arr.len, 0);
    freeKeyOpFieldValuesArray(arr);

    SWSSProducerStateTable_del(pst, "mykey3");
    SWSSProducerStateTable_del(pst, "mykey4");
    SWSSProducerStateTable_del(pst, "mykey5");

    SWSSConsumerStateTable_pops(cst, &arr);
    kfvs = takeKeyOpFieldValuesArray(arr);
    sortKfvs(kfvs);
    freeKeyOpFieldValuesArray(arr);

    ASSERT_EQ(kfvs.size(), 3);
    EXPECT_EQ(kfvKey(kfvs[0]), "mykey3");
    EXPECT_EQ(kfvOp(kfvs[0]), "DEL");
    EXPECT_EQ(kfvFieldsValues(kfvs[0]).size(), 0);
    EXPECT_EQ(kfvKey(kfvs[1]), "mykey4");
    EXPECT_EQ(kfvOp(kfvs[1]), "DEL");
    EXPECT_EQ(kfvFieldsValues(kfvs[1]).size(), 0);
    EXPECT_EQ(kfvKey(kfvs[2]), "mykey5");
    EXPECT_EQ(kfvOp(kfvs[2]), "DEL");
    EXPECT_EQ(kfvFieldsValues(kfvs[2]).size(), 0);

    SWSSProducerStateTable_free(pst);
    SWSSConsumerStateTable_free(cst);
    int8_t flushStatus;
    SWSSDBConnector_flushdb(db, &flushStatus);
    SWSSDBConnector_free(db);
}

TEST(c_api, SubscriberStateTable) {
    clearDB();
    SWSSStringManager sm;

    SWSSDBConnector db;
    SWSSDBConnector_new_named("TEST_DB", 1000, true, &db);
    SWSSSubscriberStateTable sst;
    SWSSSubscriberStateTable_new(db, "mytable", nullptr, nullptr, &sst);

    int32_t fd;
    SWSSSubscriberStateTable_getFd(sst, &fd);

    SWSSSelectResult result;
    SWSSSubscriberStateTable_readData(sst, 300, true, &result);
    EXPECT_EQ(result, SWSSSelectResult_TIMEOUT);
    SWSSKeyOpFieldValuesArray arr;
    SWSSSubscriberStateTable_pops(sst, &arr);
    EXPECT_EQ(arr.len, 0);
    freeKeyOpFieldValuesArray(arr);

    SWSSDBConnector_hset(db, "mytable:mykey", "myfield", sm.makeStrRef("myvalue"));
    SWSSSubscriberStateTable_readData(sst, 300, true, &result);
    EXPECT_EQ(result, SWSSSelectResult_DATA);
    SWSSSubscriberStateTable_pops(sst, &arr);
    vector<KeyOpFieldsValuesTuple> kfvs = takeKeyOpFieldValuesArray(arr);
    sortKfvs(kfvs);
    freeKeyOpFieldValuesArray(arr);

    ASSERT_EQ(kfvs.size(), 1);
    EXPECT_EQ(kfvKey(kfvs[0]), "mykey");
    EXPECT_EQ(kfvOp(kfvs[0]), "SET");
    ASSERT_EQ(kfvFieldsValues(kfvs[0]).size(), 1);
    EXPECT_EQ(kfvFieldsValues(kfvs[0])[0].first, "myfield");
    EXPECT_EQ(kfvFieldsValues(kfvs[0])[0].second, "myvalue");

    SWSSSubscriberStateTable_free(sst);
    int8_t flushStatus;
    SWSSDBConnector_flushdb(db, &flushStatus);
    SWSSDBConnector_free(db);
}

static testing::AssertionResult succeeded(SWSSResult result) {
    if (result.exception == SWSSException_None)
        return testing::AssertionSuccess();

    auto failure = testing::AssertionFailure();
    failure << SWSSStrRef_c_str(reinterpret_cast<SWSSStrRef>(result.message));
    SWSSString_free(result.message);
    SWSSString_free(result.location);
    return failure;
}

TEST(c_api, ZmqConsumerProducerStateTable) {
    clearDB();
    SWSSStringManager sm;

    SWSSDBConnector db;
    ASSERT_TRUE(succeeded(SWSSDBConnector_new_named("TEST_DB", 1000, true, &db)));

    // A process-local Linux abstract socket leaves no socket file to clean up.
    const string endpoint = "ipc://@swsscommon-c-api-" + to_string(getpid());
    SWSSZmqServer srv;
    ASSERT_TRUE(succeeded(SWSSZmqServer_new(endpoint.c_str(), &srv)));
    SWSSZmqClient cli;
    ASSERT_TRUE(succeeded(SWSSZmqClient_new(endpoint.c_str(), &cli)));
    int8_t isConnected;
    ASSERT_TRUE(succeeded(SWSSZmqClient_isConnected(cli, &isConnected)));
    ASSERT_TRUE(isConnected);
    ASSERT_TRUE(succeeded(SWSSZmqClient_connect(cli)));

    SWSSZmqProducerStateTable pst;
    ASSERT_TRUE(succeeded(SWSSZmqProducerStateTable_new(db, "mytable", cli, false, &pst)));
    SWSSZmqConsumerStateTable cst;
    ASSERT_TRUE(succeeded(SWSSZmqConsumerStateTable_new(db, "mytable", srv, nullptr, nullptr, &cst)));

    int32_t fd;
    SWSSZmqConsumerStateTable_getFd(cst, &fd);

    const SWSSDBConnectorOpaque *dbConnector;
    SWSSZmqConsumerStateTable_getDbConnector(cst, &dbConnector);
    ASSERT_EQ(dbConnector, db);

    SWSSKeyOpFieldValuesArray arr;
    SWSSZmqConsumerStateTable_pops(cst, &arr);
    ASSERT_EQ(arr.len, 0);
    freeKeyOpFieldValuesArray(arr);

    for (int flag = 0; flag < 2; flag++) {
        SWSSFieldValueTuple values_key1_data[2] = {
            {.field = "myfield1", .value = sm.makeString("myvalue1")},
            {.field = "myfield2", .value = sm.makeString("myvalue2")}};
        SWSSFieldValueArray values_key1 = {
            .len = 2,
            .data = values_key1_data,
        };

        SWSSFieldValueTuple values_key2_data[1] = {
            {.field = "myfield3", .value = sm.makeString("myvalue3")}};
        SWSSFieldValueArray values_key2 = {
            .len = 1,
            .data = values_key2_data,
        };

        SWSSKeyOpFieldValues arr_data[2] = {
            {.key = "mykey1", .operation = SWSSKeyOperation_SET, .fieldValues = values_key1},
            {.key = "mykey2", .operation = SWSSKeyOperation_SET, .fieldValues = values_key2}};
        arr = {.len = 2, .data = arr_data};

        if (flag == 0)
            for (uint64_t i = 0; i < arr.len; i++)
                SWSSZmqProducerStateTable_set(pst, arr.data[i].key, arr.data[i].fieldValues);
        else
            SWSSZmqClient_sendMsg(cli, "TEST_DB", "mytable", arr);
        sleep(2);

        SWSSSelectResult result;
        SWSSZmqConsumerStateTable_readData(cst, 1500, true, &result);
        SWSSZmqConsumerStateTable_pops(cst, &arr);

        vector<KeyOpFieldsValuesTuple> kfvs = takeKeyOpFieldValuesArray(arr);
        sortKfvs(kfvs);
        freeKeyOpFieldValuesArray(arr);

        ASSERT_EQ(kfvs.size(), 2);
        EXPECT_EQ(kfvKey(kfvs[0]), "mykey1");
        EXPECT_EQ(kfvOp(kfvs[0]), "SET");
        vector<pair<string, string>> &fieldValues0 = kfvFieldsValues(kfvs[0]);
        ASSERT_EQ(fieldValues0.size(), 2);
        EXPECT_EQ(fieldValues0[0].first, "myfield1");
        EXPECT_EQ(fieldValues0[0].second, "myvalue1");
        EXPECT_EQ(fieldValues0[1].first, "myfield2");
        EXPECT_EQ(fieldValues0[1].second, "myvalue2");

        EXPECT_EQ(kfvKey(kfvs[1]), "mykey2");
        EXPECT_EQ(kfvOp(kfvs[1]), "SET");
        vector<pair<string, string>> &fieldValues1 = kfvFieldsValues(kfvs[1]);
        ASSERT_EQ(fieldValues1.size(), 1);
        EXPECT_EQ(fieldValues1[0].first, "myfield3");
        EXPECT_EQ(fieldValues1[0].second, "myvalue3");

        SWSSZmqConsumerStateTable_pops(cst, &arr);
        ASSERT_EQ(arr.len, 0);
        freeKeyOpFieldValuesArray(arr);

        arr_data[0] = {.key = "mykey3", .operation = SWSSKeyOperation_DEL, .fieldValues = {}};
        arr_data[1] = {.key = "mykey4", .operation = SWSSKeyOperation_DEL, .fieldValues = {}};
        arr = {.len = 2, .data = arr_data};

        if (flag == 0)
            for (uint64_t i = 0; i < arr.len; i++)
                SWSSZmqProducerStateTable_del(pst, arr.data[i].key);
        else
            SWSSZmqClient_sendMsg(cli, "TEST_DB", "mytable", arr);
        sleep(2);

        SWSSZmqConsumerStateTable_readData(cst, 500, true, &result);
        SWSSZmqConsumerStateTable_pops(cst, &arr);

        kfvs = takeKeyOpFieldValuesArray(arr);
        sortKfvs(kfvs);
        freeKeyOpFieldValuesArray(arr);

        ASSERT_EQ(kfvs.size(), 2);
        EXPECT_EQ(kfvKey(kfvs[0]), "mykey3");
        EXPECT_EQ(kfvOp(kfvs[0]), "DEL");
        EXPECT_EQ(kfvFieldsValues(kfvs[0]).size(), 0);
        EXPECT_EQ(kfvKey(kfvs[1]), "mykey4");
        EXPECT_EQ(kfvOp(kfvs[1]), "DEL");
        EXPECT_EQ(kfvFieldsValues(kfvs[1]).size(), 0);
    }

    SWSSZmqServer_free(srv);

    SWSSZmqProducerStateTable_free(pst);
    SWSSZmqConsumerStateTable_free(cst);

    SWSSZmqClient_free(cli);

    int8_t flushStatus;
    SWSSDBConnector_flushdb(db, &flushStatus);
    SWSSDBConnector_free(db);
}

TEST(c_api, EventPublisher) {
    SWSSStringManager sm;

    // Test EventPublisher creation
    SWSSEventPublisher publisher;
    SWSSResult result = SWSSEventPublisher_new("test-module", &publisher);
    EXPECT_EQ(result.exception, SWSSException_None);
    EXPECT_NE(publisher, nullptr);

    // Test publishing event without parameters
    result = SWSSEventPublisher_publish(publisher, "test-event", nullptr);
    EXPECT_EQ(result.exception, SWSSException_None);

    // Test publishing event with parameters
    SWSSFieldValueTuple params[2] = {
        {.field = "param1", .value = sm.makeString("value1")},
        {.field = "param2", .value = sm.makeString("value2")}
    };
    SWSSFieldValueArray param_array = {.len = 2, .data = params};
    result = SWSSEventPublisher_publish(publisher, "test-event-with-params", &param_array);
    EXPECT_EQ(result.exception, SWSSException_None);

    // Test deinitialize
    result = SWSSEventPublisher_deinit(publisher);
    EXPECT_EQ(result.exception, SWSSException_None);

    // Test free
    result = SWSSEventPublisher_free(publisher);
    EXPECT_EQ(result.exception, SWSSException_None);

    // Test error handling - invalid publisher
    result = SWSSEventPublisher_publish(nullptr, "test-event", nullptr);
    EXPECT_NE(result.exception, SWSSException_None);
    if (result.location) SWSSString_free(result.location);
    if (result.message) SWSSString_free(result.message);

    // Test error handling - invalid event_tag
    SWSSEventPublisher publisher2;
    result = SWSSEventPublisher_new("test-module2", &publisher2);
    EXPECT_EQ(result.exception, SWSSException_None);

    result = SWSSEventPublisher_publish(publisher2, nullptr, nullptr);
    EXPECT_NE(result.exception, SWSSException_None);
    if (result.location) SWSSString_free(result.location);
    if (result.message) SWSSString_free(result.message);

    // Clean up
    SWSSEventPublisher_free(publisher2);
}

TEST(c_api, exceptions) {
    SWSSDBConnector db = nullptr;
    SWSSResult result = SWSSDBConnector_new_tcp(0, "127.0.0.1", 1, 1000, &db);
    ASSERT_EQ(db, nullptr);
    ASSERT_NE(result.exception, SWSSException_None);
    ASSERT_NE(result.location, nullptr);
    ASSERT_NE(result.message, nullptr);

    const char *cstr = SWSSStrRef_c_str((SWSSStrRef)result.location);
    EXPECT_EQ(SWSSStrRef_length((SWSSStrRef)result.location), strlen(cstr));
    printf("Exception location: %s\n", cstr);
    cstr = SWSSStrRef_c_str((SWSSStrRef)result.message);
    EXPECT_EQ(SWSSStrRef_length((SWSSStrRef)result.message), strlen(cstr));
    printf("Exception message: %s\n", cstr);

    SWSSString_free(result.location);
    SWSSString_free(result.message);
}

TEST(c_api, Logger) {
    
    clearDB();
    SWSSStringManager sm;

    SWSSDBConnector db;
    SWSSFieldValueArray fvs;

    SWSSDBConnector_new_named("CONFIG_DB", 1000, true, &db);

    SWSSLogger_linkToDbWithOutput(LOG_NAME_FOR_TEST, logLevelNotify, "NOTICE", logOutputNotify, "SYSLOG");
    SWSSLogger_restartLogger();

    sleep(1);

    cout << "Checking log level for " << LOG_NAME_FOR_TEST << endl;
    EXPECT_STREQ(LOG_LEVEL_FOR_TEST, "NOTICE");
    cout << "Checking log output for " << LOG_NAME_FOR_TEST << endl;
    EXPECT_STREQ(LOG_OUTPUT_FOR_TEST, "SYSLOG");

    cout << "Setting log level/output for " << LOG_NAME_FOR_TEST << endl;
    SWSSTable tbl;
    SWSSTable_new(db, "LOGGER", &tbl);
    SWSSFieldValueTuple data[2] = {{.field = DAEMON_LOGLEVEL, .value = sm.makeString("DEBUG")},
                                   {.field = DAEMON_LOGOUTPUT, .value = sm.makeString("STDOUT")}};
    fvs.len = 2;
    fvs.data = data;
    SWSSTable_set(tbl, LOG_NAME_FOR_TEST, fvs);

    sleep(1);

    cout << "Checking log level for " << LOG_NAME_FOR_TEST << endl;
    EXPECT_STREQ(LOG_LEVEL_FOR_TEST, "DEBUG");
    cout << "Checking log output for " << LOG_NAME_FOR_TEST << endl;
    EXPECT_STREQ(LOG_OUTPUT_FOR_TEST, "STDOUT");
}
