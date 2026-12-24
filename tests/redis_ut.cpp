#include <iostream>
#include <memory>
#include <thread>
#include <algorithm>
#include <deque>
#include <system_error>
#include <gmock/gmock.h>
#include "gtest/gtest.h"
#include "common/dbconnector.h"
#include "common/producertable.h"
#include "common/consumertable.h"
#include "common/notificationconsumer.h"
#include "common/notificationproducer.h"
#include "common/redisclient.h"
#include "common/redisreply.h"
#include "common/select.h"
#include "common/selectableevent.h"
#include "common/selectabletimer.h"
#include "common/table.h"
#include "common/dbinterface.h"
#include "common/sonicv2connector.h"
#include "common/redisutility.h"

using namespace std;
using namespace swss;
using namespace testing;

#define NUMBER_OF_THREADS   (64) // Spawning more than 256 threads causes libc++ to except
#define NUMBER_OF_OPS     (1000)
#define MAX_FIELDS_DIV      (30) // Testing up to 30 fields objects
#define PRINT_SKIP          (10) // Print + for Producer and - for Consumer for every 100 ops

int getMaxFields(int i)
{
    return (i/MAX_FIELDS_DIV) + 1;
}

string key(int i)
{
    return string("key") + to_string(i);
}

string field(int i)
{
    return string("field") + to_string(i);
}

string value(int i)
{
    return string("value") + to_string(i);
}

bool IsDigit(char ch)
{
    return (ch >= '0') && (ch <= '9');
}

int readNumberAtEOL(const string& str)
{
    auto pos = find_if(str.begin(), str.end(), IsDigit);
    istringstream is(str.substr(pos - str.begin()));
    int ret;

    is >> ret;
    return ret;
}

void validateFields(const string& key, const vector<FieldValueTuple>& f)
{
    unsigned int maxNumOfFields = getMaxFields(readNumberAtEOL(key));
    int i = 0;
    EXPECT_EQ(maxNumOfFields, f.size());

    for (auto fv : f)
    {
        EXPECT_EQ(i, readNumberAtEOL(fvField(fv)));
        EXPECT_EQ(i, readNumberAtEOL(fvValue(fv)));
        i++;
    }
}

void producerWorker(int index)
{
    string tableName = "UT_REDIS_THREAD_" + to_string(index);
    DBConnector db("TEST_DB", 0, true);
    ProducerTable p(&db, tableName);

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        vector<FieldValueTuple> fields;
        int maxNumOfFields = getMaxFields(i);
        for (int j = 0; j < maxNumOfFields; j++)
        {
            FieldValueTuple t(field(j), value(j));
            fields.push_back(t);
        }

        if ((i % 100) == 0)
            cout << "+" << flush;

        p.set(key(i), fields);
    }

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        p.del(key(i));
    }
}

void consumerWorker(int index)
{
    string tableName = "UT_REDIS_THREAD_" + to_string(index);
    DBConnector db("TEST_DB", 0, true);
    ConsumerTable c(&db, tableName);
    Select cs;
    Selectable *selectcs;
    int numberOfKeysSet = 0;
    int numberOfKeyDeleted = 0;
    int ret, i = 0;
    KeyOpFieldsValuesTuple kco;

    cs.addSelectable(&c);
    while ((ret = cs.select(&selectcs)) == Select::OBJECT)
    {
        c.pop(kco);
        if (kfvOp(kco) == "SET")
        {
            numberOfKeysSet++;
            validateFields(kfvKey(kco), kfvFieldsValues(kco));
        } else
        {
            numberOfKeyDeleted++;
        }

        if ((i++ % 100) == 0)
            cout << "-" << flush;

        if ((numberOfKeysSet == NUMBER_OF_OPS) &&
            (numberOfKeyDeleted == NUMBER_OF_OPS))
            break;
    }

    EXPECT_EQ(ret, Select::OBJECT);
}

void clearDB()
{
    DBConnector db("TEST_DB", 0, true);
    RedisReply r(&db, "FLUSHALL", REDIS_REPLY_STATUS);
    r.checkStatusOK();
}

long long commandCallCount(DBConnector& connector, const string& command)
{
    RedisReply reply(&connector, "INFO commandstats", REDIS_REPLY_STRING);
    const string info = reply.getReply<string>();
    const string prefix = "cmdstat_" + command + ":calls=";
    const string::size_type start = info.find(prefix);
    if (start == string::npos)
    {
        return 0;
    }

    const string::size_type valueStart = start + prefix.size();
    const string::size_type valueEnd = info.find(',', valueStart);
    return stoll(info.substr(valueStart, valueEnd - valueStart));
}

long long configurationWriteCallCount(DBConnector& connector)
{
    // Redis 7 and later report subcommands separately; older versions report
    // CONFIG as a single command.
    return commandCallCount(connector, "config") +
           commandCallCount(connector, "config|set");
}

// Add "useDbId" to test connector objects made with dbId/dbName
void TableBasicTest(string tableName, bool useDbId = false)
{

    DBConnector *db;
    DBConnector db1("TEST_DB", 0, true);

    int dbId = db1.getDbId();

    // Use dbId to construct a DBConnector
    DBConnector db_dup(dbId, "localhost", 6379, 0);
    cout << "db_dup separator: " << SonicDBConfig::getSeparator(&db_dup) << endl;

    if (useDbId)
    {
        db = &db_dup;
    }
    else
    {
        db = &db1;
    }

    Table t(db, tableName);

    clearDB();
    cout << "Starting table manipulations" << endl;

    string key_1 = "a";
    string key_2 = "b";
    vector<FieldValueTuple> values;

    for (int i = 1; i < 4; i++)
    {
        string field = "field_" + to_string(i);
        string value = to_string(i);
        values.push_back(make_pair(field, value));
    }

    cout << "- Step 1. SET" << endl;
    cout << "Set key [a] field_1:1 field_2:2 field_3:3" << endl;
    cout << "Set key [b] field_1:1 field_2:2 field_3:3" << endl;

    t.set(key_1, values);
    t.set(key_2, values);

    cout << "- Step 2. GET_TABLE_KEYS" << endl;
    vector<string> keys;
    t.getKeys(keys);
    EXPECT_EQ(keys.size(), (size_t)2);

    for (auto k : keys)
    {
        cout << "Get key [" << k << "]" << flush;
        EXPECT_EQ(k.length(), (size_t)1);
    }

    cout << "- Step 3. GET_TABLE_CONTENT" << endl;
    vector<KeyOpFieldsValuesTuple> tuples;
    t.getContent(tuples);

    cout << "Get total " << tuples.size() << " number of entries" << endl;
    EXPECT_EQ(tuples.size(), (size_t)2);

    for (auto tuple: tuples)
    {
        cout << "Get key [" << kfvKey(tuple) << "]" << flush;
        unsigned int size_v = 3;
        EXPECT_EQ(kfvFieldsValues(tuple).size(), size_v);
        for (auto fv: kfvFieldsValues(tuple))
        {
            string value_1 = "1", value_2 = "2";
            cout << " " << fvField(fv) << ":" << fvValue(fv) << flush;
            if (fvField(fv) == "field_1")
            {
                EXPECT_EQ(fvValue(fv), value_1);
            }
            if (fvField(fv) == "field_2")
            {
                EXPECT_EQ(fvValue(fv), value_2);
            }
        }
        cout << endl;
    }

    cout << "- Step 4. DEL" << endl;
    cout << "Delete key [a]" << endl;
    t.del(key_1);

    cout << "- Step 5. GET" << endl;
    cout << "Get key [a] and key [b]" << endl;
    EXPECT_EQ(t.get(key_1, values), false);
    t.get(key_2, values);

    cout << "Get key [b]" << flush;
    for (auto fv: values)
    {
        string value_1 = "1", value_2 = "2";
        cout << " " << fvField(fv) << ":" << fvValue(fv) << flush;
        if (fvField(fv) == "field_1")
        {
            EXPECT_EQ(fvValue(fv), value_1);
        }
        if (fvField(fv) == "field_2")
        {
            EXPECT_EQ(fvValue(fv), value_2);
        }
    }
    cout << endl;

    cout << "- Step 6. DEL and GET_TABLE_CONTENT" << endl;
    cout << "Delete key [b]" << endl;
    t.del(key_2);
    t.getContent(tuples);

    EXPECT_EQ(tuples.size(), unsigned(0));

    cout << "- Step 7. hset and hget" << endl;
    string key = "k";
    string field_1 = "f1";
    string value_1_set = "v1";
    string field_2 = "f2";
    string value_2_set = "v2";
    string field_empty = "";
    string value_empty = "";
    t.hset(key, field_1, value_1_set);
    t.hset(key, field_2, value_2_set);
    t.hset(key, field_empty, value_empty);

    string value_got;
    t.hget(key, field_1, value_got);
    EXPECT_EQ(value_1_set, value_got);

    t.hget(key, field_2, value_got);
    EXPECT_EQ(value_2_set, value_got);

    bool r = t.hget(key, field_empty, value_got);
    ASSERT_TRUE(r);
    EXPECT_EQ(value_empty, value_got);

    r = t.hget(key, "e", value_got);
    ASSERT_FALSE(r);

    cout << "Done." << endl;
}

TEST(DBConnector, RedisClientName)
{
    DBConnector db("TEST_DB", 0, true);

    string client_name = "";
    sleep(1);
    EXPECT_EQ(db.getClientName(), client_name);

    client_name = "foo";
    db.setClientName(client_name);
    sleep(1);
    EXPECT_EQ(db.getClientName(), client_name);

    client_name = "bar";
    db.setClientName(client_name);
    sleep(1);
    EXPECT_EQ(db.getClientName(), client_name);

    client_name = "foobar";
    db.setClientName(client_name);
    sleep(1);
    EXPECT_EQ(db.getClientName(), client_name);
}

TEST(DBConnector, setTimeout)
{
    DBConnector db("TEST_DB", 0, true);
    Table t(&db, "TEST_TIMEOUT");

    db.setTimeout(2000);

    t.hset("key1", "field1", "value1");
    string value_got;
    ASSERT_TRUE(t.hget("key1", "field1", value_got));
    EXPECT_EQ("value1", value_got);

    db.setTimeout(0);

    ASSERT_TRUE(t.hget("key1", "field1", value_got));
    EXPECT_EQ("value1", value_got);

    t.hdel("key1", "field1");
}

TEST(DBConnector, DBInterface)
{
    DBConnector statsDb("TEST_DB", 0, true);
    const long long configCalls = configurationWriteCallCount(statsDb);

    DBInterface dbintf;
    dbintf.set_redis_kwargs("", "127.0.0.1", 6379);
    dbintf.connect(15, "TEST_DB");

    EXPECT_EQ(configCalls, configurationWriteCallCount(statsDb));

    SonicV2Connector_Native db;
    db.connect("TEST_DB");
    db.set("TEST_DB", "key0", "field1", "value2");
    auto fvs = db.get_all("TEST_DB", "key0");
    auto rc = fvs.find("field1");
    db.close();
    EXPECT_NE(rc, fvs.end());
    EXPECT_EQ(rc->second, "value2");
}

TEST(DBConnector, RedisClient)
{
    DBConnector db("TEST_DB", 0, true);

    clearDB();
    cout << "Starting table manipulations" << endl;

    string key_1 = "a";
    string key_2 = "b";
    vector<FieldValueTuple> values;

    for (int i = 1; i < 4; i++)
    {
        string field = "field_" + to_string(i);
        string value = to_string(i);
        values.push_back(make_pair(field, value));
    }

    cout << "- Step 1. SET" << endl;
    cout << "Set key [a] field_1:1 field_2:2 field_3:3" << endl;
    cout << "Set key [b] field_1:1 field_2:2 field_3:3" << endl;

    db.hmset(key_1, values.begin(), values.end());
    db.hmset(key_2, values.begin(), values.end());

    cout << "- Step 2. GET_TABLE_KEYS" << endl;
    auto keys = db.keys("*");
    EXPECT_EQ(keys.size(), (size_t)2);

    for (auto k : keys)
    {
        cout << "Get key [" << k << "]" << flush;
        EXPECT_EQ(k.length(), (size_t)1);
    }

    cout << "- Step 3. GET_TABLE_CONTENT" << endl;

    for (auto k : keys)
    {
        cout << "Get key [" << k << "]" << flush;
        auto fvs = db.hgetall(k);
        unsigned int size_v = 3;
        EXPECT_EQ(fvs.size(), size_v);
        for (auto fv: fvs)
        {
            string value_1 = "1", value_2 = "2";
            cout << " " << fvField(fv) << ":" << fvValue(fv) << flush;
            if (fvField(fv) == "field_1")
            {
                EXPECT_EQ(fvValue(fv), value_1);
            }
            if (fvField(fv) == "field_2")
            {
                EXPECT_EQ(fvValue(fv), value_2);
            }
        }
        cout << endl;
    }

    cout << "- Step 4. HDEL single field" << endl;
    cout << "Delete field_2 under key [a]" << endl;
    int64_t rval = db.hdel(key_1, "field_2");
    EXPECT_EQ(rval, 1);

    auto fvs = db.hgetall(key_1);
    EXPECT_EQ(fvs.size(), 2);
    for (auto fv: fvs)
    {
        string value_1 = "1", value_3 = "3";
        cout << " " << fvField(fv) << ":" << fvValue(fv) << flush;
        if (fvField(fv) == "field_1")
        {
            EXPECT_EQ(fvValue(fv), value_1);
        }
        if (fvField(fv) == "field_3")
        {
            EXPECT_EQ(fvValue(fv), value_3);
        }

        ASSERT_FALSE(fvField(fv) == "2");
    }
    cout << endl;

    cout << "- Step 5. DEL" << endl;
    cout << "Delete key [a]" << endl;
    db.del(key_1);

    cout << "- Step 6. GET" << endl;
    cout << "Get key [a] and key [b]" << endl;
    fvs = db.hgetall(key_1);
    EXPECT_TRUE(fvs.empty());
    fvs = db.hgetall(key_2);

    cout << "Get key [b]" << flush;
    for (auto fv: fvs)
    {
        string value_1 = "1", value_2 = "2";
        cout << " " << fvField(fv) << ":" << fvValue(fv) << flush;
        if (fvField(fv) == "field_1")
        {
            EXPECT_EQ(fvValue(fv), value_1);
        }
        if (fvField(fv) == "field_2")
        {
            EXPECT_EQ(fvValue(fv), value_2);
        }
    }
    cout << endl;

    cout << "- Step 7. HDEL multiple fields" << endl;
    cout << "Delete field_2, field_3 under key [b]" << endl;
    rval = db.hdel(key_2, vector<string>({"field_2", "field_3"}));
    EXPECT_EQ(rval, 2);

    fvs = db.hgetall(key_2);
    EXPECT_EQ(fvs.size(), 1);
    for (auto fv: fvs)
    {
        string value_1 = "1";
        cout << " " << fvField(fv) << ":" << fvValue(fv) << flush;
        if (fvField(fv) == "field_1")
        {
            EXPECT_EQ(fvValue(fv), value_1);
        }

        ASSERT_FALSE(fvField(fv) == "field_2");
        ASSERT_FALSE(fvField(fv) == "field_3");
    }
    cout << endl;

    cout << "- Step 8. DEL and GET_TABLE_CONTENT" << endl;
    cout << "Delete key [b]" << endl;
    db.del(key_2);
    fvs = db.hgetall(key_2);

    EXPECT_TRUE(fvs.empty());

    // Note: ignore deprecated compilation error in unit test
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    RedisClient client(&db);
#pragma GCC diagnostic pop
    bool rc = db.set("testkey", "testvalue");
    EXPECT_TRUE(rc);

    cout << "Done." << endl;
}

TEST(DBConnector, HmsetAndDel)
{
    DBConnector db("TEST_DB", 0, true);
    clearDB();

    unordered_map<string, vector<pair<string, string>>> multiHash;
    vector<FieldValueTuple> values;
    values.push_back(make_pair("field_1", "1"));
    values.push_back(make_pair("field_2", "2"));
    
    vector<string> keys;
    for (int idx =0; idx<10; idx++)
    {
        string key = "hash_key_" + to_string(idx);
        multiHash[key] = values;
        keys.push_back(key);
    }
    
    // set multiple hash with hmset
    db.hmset(multiHash);
    
    // check all key exist
    for (auto& key : keys)
    {
        auto fvs = db.hgetall(key);
        EXPECT_EQ(fvs.size(), 2);

        for (auto fv: fvs)
        {
            string value_1 = "1", value_2 = "2";
            if (fvField(fv) == "field_1")
            {
                EXPECT_EQ(fvValue(fv), value_1);
            }
            if (fvField(fv) == "field_2")
            {
                EXPECT_EQ(fvValue(fv), value_2);
            }
        }
    }
    
    // delete multiple hash with del
    db.del(keys);
    
    // check all key deleted
    for (auto& key : keys)
    {
        auto fvs = db.hgetall(key);
        EXPECT_EQ(fvs.size(), 0);
    }
}

TEST(DBConnector, DelMultipleKeys)
{
    DBConnector db("TEST_DB", 0, true);
    clearDB();

    vector<size_t> num_keys = {1, 128, 300};
    vector<string> keys;
    for (size_t i = 0; i < num_keys.size(); ++i)
    {
        size_t num_key = num_keys[i];
        if (i > 0)
        {
            keys.clear();
        }
        for (size_t j = 0; j < num_key; ++j)
        {
            string key = "hash_key_" + to_string(j);
            db.set(key, "value");
            keys.push_back(key);
        }
        EXPECT_EQ(db.keys("*").size(), num_key);

        db.del(keys);
        EXPECT_EQ(db.keys("*").size(), 0);
    }
}

TEST(DBConnector, test)
{
    thread *producerThreads[NUMBER_OF_THREADS];
    thread *consumerThreads[NUMBER_OF_THREADS];

    clearDB();

    cout << "Starting " << NUMBER_OF_THREADS*2 << " producers and consumers on redis" << endl;
    /* Starting the consumer before the producer */
    for (int i = 0; i < NUMBER_OF_THREADS; i++)
    {
        consumerThreads[i] = new thread(consumerWorker, i);
        producerThreads[i] = new thread(producerWorker, i);
    }

    cout << "Done. Waiting for all job to finish " << NUMBER_OF_OPS << " jobs." << endl;

    for (int i = 0; i < NUMBER_OF_THREADS; i++)
    {
        producerThreads[i]->join();
        delete producerThreads[i];
        consumerThreads[i]->join();
        delete consumerThreads[i];
    }
    cout << endl << "Done." << endl;
}

TEST(DBConnector, multitable)
{
    DBConnector db("TEST_DB", 0, true);
    ConsumerTable *consumers[NUMBER_OF_THREADS];
    thread *producerThreads[NUMBER_OF_THREADS];
    KeyOpFieldsValuesTuple kco;
    Select cs;
    int numberOfKeysSet = 0;
    int numberOfKeyDeleted = 0;
    int ret = 0, i;

    clearDB();

    cout << "Starting " << NUMBER_OF_THREADS*2 << " producers and consumers on redis, using single thread for consumers and thread per producer" << endl;

    /* Starting the consumer before the producer */
    for (i = 0; i < NUMBER_OF_THREADS; i++)
    {
        consumers[i] = new ConsumerTable(&db, string("UT_REDIS_THREAD_") +
                                         to_string(i));
        producerThreads[i] = new thread(producerWorker, i);
    }

    for (i = 0; i < NUMBER_OF_THREADS; i++)
        cs.addSelectable(consumers[i]);

    while (1)
    {
        Selectable *is;

        ret = cs.select(&is);
        EXPECT_EQ(ret, Select::OBJECT);

        ((ConsumerTable *)is)->pop(kco);
        if (kfvOp(kco) == "SET")
        {
            numberOfKeysSet++;
            validateFields(kfvKey(kco), kfvFieldsValues(kco));
        } else
        {
            numberOfKeyDeleted++;
            if ((numberOfKeyDeleted % 100) == 0)
                cout << "-" << flush;
        }

        if ((numberOfKeysSet == NUMBER_OF_OPS * NUMBER_OF_THREADS) &&
            (numberOfKeyDeleted == NUMBER_OF_OPS * NUMBER_OF_THREADS))
            break;
    }

    /* Making sure threads stops execution */
    for (i = 0; i < NUMBER_OF_THREADS; i++)
    {
        producerThreads[i]->join();
        delete consumers[i];
        delete producerThreads[i];
    }

    cout << endl << "Done." << endl;
}


void notificationProducer()
{
    sleep(1);

    DBConnector db("TEST_DB", 0, true);
    NotificationProducer np(&db, "UT_REDIS_CHANNEL");

    vector<FieldValueTuple> values;
    FieldValueTuple tuple("foo", "bar");
    values.push_back(tuple);

    cout << "Starting sending notification producer" << endl;
    np.send("a", "b", values);
}

TEST(DBConnector, notifications)
{
    DBConnector db("TEST_DB", 0, true);
    NotificationConsumer nc(&db, "UT_REDIS_CHANNEL");
    Select s;
    s.addSelectable(&nc);
    Selectable *sel;
    int value = 1;

    clearDB();

    thread np(notificationProducer);

    int result = s.select(&sel, 2000);
    if (result == Select::OBJECT)
    {
        cout << "Got notification from producer" << endl;

        value = 2;

        string op, data;
        vector<FieldValueTuple> values;

        nc.pop(op, data, values);

        EXPECT_EQ(op, "a");
        EXPECT_EQ(data, "b");

        auto v = values.at(0);

        EXPECT_EQ(fvField(v), "foo");
        EXPECT_EQ(fvValue(v), "bar");
    }

    np.join();
    EXPECT_EQ(value, 2);
}

void notificationProducerSendsMultipleNotifications()
{
    DBConnector db("TEST_DB", 0, true);
    NotificationProducer np(&db, "UT_REDIS_CHANNEL");

    vector<FieldValueTuple> values;
    values.push_back({FieldValueTuple("foo", "bar")});

    cout << "Starting sending notification producer" << endl;
    np.send("a", "b", values);

    values.clear();
    values.push_back({FieldValueTuple("foo1", "bar1")});
    values.push_back({FieldValueTuple("foo2", "bar2")});
    np.send("x", "y", values);
}

TEST(DBConnector, multipleNotifications)
{
    DBConnector db("TEST_DB", 0, true);
    NotificationConsumer nc(&db, "UT_REDIS_CHANNEL");
    Select s;
    s.addSelectable(&nc);
    Selectable *sel;
    int value = 1;

    clearDB();

    notificationProducerSendsMultipleNotifications();
    // Wait long enough so notifications are ready in the notification queue
    // for consumer.
    sleep(2);

    int result = s.select(&sel, 2000);
    if (result == Select::OBJECT)
    {
        cout << "Got notification from producer" << endl;

        deque<KeyOpFieldsValuesTuple> entries;
        nc.pops(entries);
        EXPECT_EQ(entries.size(), 2);

        for (const auto& entry : entries) {
            const std::string &op = kfvOp(entry);
            const std::string &data = kfvKey(entry);
            vector<FieldValueTuple> fvs = kfvFieldsValues(entry);

            if ((op == "a") && (data == "b"))
            {
                EXPECT_EQ(fvs.size(), 1);

                auto v = fvs.at(0);
                EXPECT_EQ(fvField(v), "foo");
                EXPECT_EQ(fvValue(v), "bar");
                ++value;
            }
            else if (op == "x" && data == "y")
            {
                EXPECT_EQ(fvs.size(), 2);

                auto v = fvs.at(0);
                EXPECT_EQ(fvField(v), "foo1");
                EXPECT_EQ(fvValue(v), "bar1");

                v = fvs.at(1);
                EXPECT_EQ(fvField(v), "foo2");
                EXPECT_EQ(fvValue(v), "bar2");
                ++value;
            }
        }
    }

    EXPECT_EQ(value, 3);
}

void selectableEventThread(Selectable *ev, int *value)
{
    Select s;
    s.addSelectable(ev);
    Selectable *sel;

    cout << "Starting listening ... " << endl;

    int result = s.select(&sel, 2000);
    if (result == Select::OBJECT)
    {
        if (sel == ev)
        {
            cout << "Got notification" << endl;
            *value = 2;
        }
    }
}

TEST(DBConnector, selectableevent)
{
    int value = 1;
    SelectableEvent ev;
    thread t(selectableEventThread, &ev, &value);

    sleep(1);

    EXPECT_EQ(value, 1);

    ev.notify();
    t.join();

    EXPECT_EQ(value, 2);
}

TEST(Table, basic)
{
    TableBasicTest("TABLE_UT_TEST", true);
    TableBasicTest("TABLE_UT_TEST", false);
}

TEST(Table, separator_in_table_name)
{
    std::string tableName = "TABLE_UT|TEST";

    TableBasicTest(tableName, true);
    TableBasicTest(tableName, false);
}

TEST(Table, table_separator_test)
{
    TableBasicTest("TABLE_UT_TEST", true);
    TableBasicTest("TABLE_UT_TEST", false);
}

TEST(Table, ttl_test)
{
    string tableName = "TABLE_UT_TEST";
    DBConnector db("TEST_DB", 0, true);
    RedisPipeline pipeline(&db);
    Table t(&pipeline, tableName, true);

    clearDB();
    cout << "Starting table manipulations" << endl;

    string key_1 = "a";
    string key_2 = "b";
    vector<FieldValueTuple> values;

    for (int i = 1; i < 4; i++)
    {
        string field = "field_" + to_string(i);
        string value = to_string(i);
        values.push_back(make_pair(field, value));
    }
    
    int64_t initial_a_ttl = -1, initial_b_ttl = 200;
    cout << "- Step 1. SET with custom ttl" << endl;
    cout << "Set key [a] field_1:1 field_2:2 field_3:3 infinite ttl" << endl;
    cout << "Set key [b] field_1:1 field_2:2 field_3:3 200 seconds ttl" << endl;

    t.set(key_1, values, "", "", initial_a_ttl);
    t.set(key_2, values, "", "", initial_b_ttl);
    t.flush();
 
    cout << "- Step 2. GET_TTL_VALUES" << endl;
    
    int64_t a_ttl = 0, b_ttl = 0;
    // Expect that we find the two entries confgured in the DB
    EXPECT_EQ(true, t.ttl(key_1, a_ttl));
    EXPECT_EQ(true, t.ttl(key_2, b_ttl));
    
    // Expect that TTL values are the ones configured earlier
    EXPECT_EQ(a_ttl, initial_a_ttl);
    EXPECT_EQ(b_ttl, initial_b_ttl);

    cout << "Done." << endl;
}

TEST(Table, binary_data_get)
{
    DBConnector db("TEST_DB", 0, true);
    Table table(&db, "binary_data");

    const char bindata1[] = "\x11\x00\x22\x33\x44";
    const char bindata2[] = "\x11\x22\x33\x00\x44";
    auto v1 = std::string(bindata1, sizeof(bindata1));
    auto v2 = std::string(bindata2, sizeof(bindata2));
    vector<FieldValueTuple> values_set = {
        {"f1", v1},
        {"f2", v2},
    };

    table.set("k1", values_set);

    vector<FieldValueTuple> values_get;
    EXPECT_TRUE(table.get("k1", values_get));

    auto f1 = swss::fvsGetValue(values_get, "f1");
    auto f2 = swss::fvsGetValue(values_get, "f2");
    EXPECT_TRUE(f1);
    EXPECT_TRUE(f2);

    EXPECT_EQ(*f1, v1);
    EXPECT_EQ(*f2, v2);
}

TEST(DBConnector, hgetall_binary_data)
{
    DBConnector db("TEST_DB", 0, true);
    clearDB();

    // sizeof() on a real array (not a decayed pointer) includes the embedded
    // NUL plus the compiler-appended terminator, giving the exact byte count.
    const char bin_field[] = "\x66\x69\x00\x6c\x64"; // "fi\0ld"
    const char bin_value[] = "\x76\x61\x00\x75\x65"; // "va\0ue"
    auto binField = std::string(bin_field, sizeof(bin_field));
    auto binValue = std::string(bin_value, sizeof(bin_value));

    vector<FieldValueTuple> values = {
        {"plain_field", "plain_value"},
        {binField, "plain_value2"},
        {"plain_field2", binValue},
    };

    // Write via hmset (argv/len based) since it is already binary-safe;
    // this isolates the test to the hgetall read path fixed here.
    db.hmset("binary_hash", values.begin(), values.end());

    auto fvs = db.hgetall("binary_hash");
    EXPECT_EQ(fvs.size(), (size_t)3);

    auto plain = fvs.find("plain_field");
    ASSERT_NE(plain, fvs.end());
    EXPECT_EQ(plain->second, "plain_value");

    auto fieldIt = fvs.find(binField);
    ASSERT_NE(fieldIt, fvs.end());
    EXPECT_EQ(fieldIt->first.size(), binField.size());
    EXPECT_EQ(fieldIt->first, binField);
    EXPECT_EQ(fieldIt->second, "plain_value2");

    auto valueIt = fvs.find("plain_field2");
    ASSERT_NE(valueIt, fvs.end());
    EXPECT_EQ(valueIt->second.size(), binValue.size());
    EXPECT_EQ(valueIt->second, binValue);
}

TEST(DBConnector, get_all_binary_data)
{
    clearDB();

    SonicV2Connector_Native db;
    db.connect("TEST_DB");

    const char bin_value[] = "\x76\x61\x00\x75\x65"; // "va\0ue"
    auto binValue = std::string(bin_value, sizeof(bin_value));

    vector<FieldValueTuple> values = {
        {"field1", binValue},
    };
    // Write directly through the underlying DBConnector's binary-safe hmset;
    // SonicV2Connector_Native::set() itself is not binary-safe on the write
    // side and is out of scope for this fix.
    db.get_redis_client("TEST_DB").hmset("binary_key", values.begin(), values.end());

    auto fvs = db.get_all("TEST_DB", "binary_key");
    db.close();

    auto rc = fvs.find("field1");
    ASSERT_NE(rc, fvs.end());
    EXPECT_EQ(rc->second.size(), binValue.size());
    EXPECT_EQ(rc->second, binValue);
}

TEST(ProducerConsumer, Prefix)
{
    std::string tableName = "tableName";

    DBConnector db("TEST_DB", 0, true);
    ProducerTable p(&db, tableName);

    std::vector<FieldValueTuple> values;

    FieldValueTuple t("f", "v");
    values.push_back(t);

    p.set("key", values, "set", "prefix_");

    ConsumerTable c(&db, tableName);

    KeyOpFieldsValuesTuple kco;
    c.pop(kco, "prefix_");

    std::string key = kfvKey(kco);
    std::string op = kfvOp(kco);
    auto vs = kfvFieldsValues(kco);

    EXPECT_EQ(key, "key");
    EXPECT_EQ(op, "set");
    EXPECT_EQ(fvField(vs[0]), "f");
    EXPECT_EQ(fvValue(vs[0]), "v");
}

TEST(ProducerConsumer, Pop)
{
    std::string tableName = "tableName";

    DBConnector db("TEST_DB", 0, true);
    ProducerTable p(&db, tableName);

    std::vector<FieldValueTuple> values;

    FieldValueTuple t("f", "v");
    values.push_back(t);

    p.set("key", values, "set", "prefix_");

    ConsumerTable c(&db, tableName);

    std::string key;
    std::string op;
    std::vector<FieldValueTuple> fvs;

    c.pop(key, op, fvs, "prefix_");

    EXPECT_EQ(key, "key");
    EXPECT_EQ(op, "set");
    EXPECT_EQ(fvField(fvs[0]), "f");
    EXPECT_EQ(fvValue(fvs[0]), "v");
}

TEST(ProducerConsumer, Pop2)
{
    std::string tableName = "tableName";

    DBConnector db("TEST_DB", 0, true);
    ProducerTable p(&db, tableName);

    std::vector<FieldValueTuple> values;

    FieldValueTuple t("f", "v");
    values.push_back(t);
    p.set("key", values, "set", "prefix_");

    FieldValueTuple t2("f2", "v2");
    values.clear();
    values.push_back(t2);
    p.set("key", values, "set", "prefix_");

    ConsumerTable c(&db, tableName);

    std::string key;
    std::string op;
    std::vector<FieldValueTuple> fvs;

    c.pop(key, op, fvs, "prefix_");

    EXPECT_EQ(key, "key");
    EXPECT_EQ(op, "set");
    EXPECT_EQ(fvField(fvs[0]), "f");
    EXPECT_EQ(fvValue(fvs[0]), "v");

    c.pop(key, op, fvs, "prefix_");

    EXPECT_EQ(key, "key");
    EXPECT_EQ(op, "set");
    EXPECT_EQ(fvField(fvs[0]), "f2");
    EXPECT_EQ(fvValue(fvs[0]), "v2");
}

TEST(ProducerConsumer, PopEmpty)
{
    std::string tableName = "tableName";

    DBConnector db("TEST_DB", 0, true);

    ConsumerTable c(&db, tableName);

    std::string key;
    std::string op;
    std::vector<FieldValueTuple> fvs;

    c.pop(key, op, fvs, "prefix_");

    EXPECT_EQ(key, "");
    EXPECT_EQ(op, "");
    EXPECT_EQ(fvs.size(), 0U);
}

TEST(ProducerConsumer, PopNoModify)
{
    clearDB();

    std::string tableName = "tableName";

    DBConnector db("TEST_DB", 0, true);
    ProducerTable p(&db, tableName);

    std::vector<FieldValueTuple> values;

    FieldValueTuple fv("f", "v");
    values.push_back(fv);

    p.set("key", values, "set");

    ConsumerTable c(&db, tableName);

    c.setModifyRedis(false);

    std::string key;
    std::string op;
    std::vector<FieldValueTuple> fvs;

    c.pop(key, op, fvs); //, "prefixNoMod_");

    EXPECT_EQ(key, "key");
    EXPECT_EQ(op, "set");
    EXPECT_EQ(fvField(fvs[0]), "f");
    EXPECT_EQ(fvValue(fvs[0]), "v");

    Table t(&db, tableName);

    string value_got;
    bool r = t.hget("key", "f", value_got);

    ASSERT_FALSE(r);
}

TEST(ProducerConsumer, ConsumerSelectWithInitData)
{
    clearDB();

    string tableName = "tableName";
    DBConnector db("TEST_DB", 0, true);
    ProducerTable p(&db, tableName);

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        vector<FieldValueTuple> fields;
        int maxNumOfFields = getMaxFields(i);
        for (int j = 0; j < maxNumOfFields; j++)
        {
            FieldValueTuple t(field(j), value(j));
            fields.push_back(t);
        }
        if ((i % 100) == 0)
            cout << "+" << flush;

        p.set(key(i), fields);
    }

    ConsumerTable c(&db, tableName);
    Select cs;
    Selectable *selectcs;
    int ret, i = 0;
    KeyOpFieldsValuesTuple kco;

    cs.addSelectable(&c);
    int numberOfKeysSet = 0;
    while ((ret = cs.select(&selectcs)) == Select::OBJECT)
    {
        c.pop(kco);
        EXPECT_EQ(kfvOp(kco), "SET");
        numberOfKeysSet++;
        validateFields(kfvKey(kco), kfvFieldsValues(kco));

        if ((i++ % 100) == 0)
            cout << "-" << flush;

        if (numberOfKeysSet == NUMBER_OF_OPS)
            break;
    }

    /* Second select operation */
    {
        ret = cs.select(&selectcs, 1000);
        EXPECT_EQ(ret, Select::TIMEOUT);
    }

    for (i = 0; i < NUMBER_OF_OPS; i++)
    {
        p.del(key(i));
        if ((i % 100) == 0)
            cout << "+" << flush;
    }

    int numberOfKeyDeleted = 0;
    while ((ret = cs.select(&selectcs)) == Select::OBJECT)
    {
        c.pop(kco);
        EXPECT_EQ(kfvOp(kco), "DEL");
        numberOfKeyDeleted++;

        if ((i++ % 100) == 0)
            cout << "-" << flush;

        if (numberOfKeyDeleted == NUMBER_OF_OPS)
            break;
    }
    /* check select operation again */
    {
        ret = cs.select(&selectcs, 1000);
        EXPECT_EQ(ret, Select::TIMEOUT);
    }

    EXPECT_LE(numberOfKeysSet, numberOfKeyDeleted);

    cout << "Done. Waiting for all job to finish " << NUMBER_OF_OPS << " jobs." << endl;

    cout << endl << "Done." << endl;
}

TEST(Select, resultToString)
{
    auto t = Select::resultToString(Select::TIMEOUT);

    ASSERT_EQ(t, "TIMEOUT");

    auto o = Select::resultToString(Select::OBJECT);

    ASSERT_EQ(o, "OBJECT");

    auto e = Select::resultToString(Select::ERROR);

    ASSERT_EQ(e, "ERROR");

    auto u = Select::resultToString(5);

    ASSERT_EQ(u, "UNKNOWN");
}

TEST(Connector, hmset)
{
    DBConnector db("TEST_DB", 0, true);

    // test empty multi hash
    db.hmset({});
}

TEST(Connector, connectFail)
{
    // connect to an ip which is not a redis server
    EXPECT_THROW({
        try
        {
            DBConnector db(0, "1.1.1.1", 6379, 1);
        }
        catch(const std::system_error& e)
        {
            EXPECT_THAT(e.what(), HasSubstr("Unable to connect to redis - "));
            throw;
        }
    }, std::system_error);

    // connect to an invalid unix socket address
    EXPECT_THROW({
        try
        {
            DBConnector db(0, "/tmp/invalid", 1);
        }
        catch(const std::system_error& e)
        {
            EXPECT_THAT(e.what(), HasSubstr("Unable to connect to redis (unix-socket) - "));
            throw;
        }
    }, std::system_error);
}

TEST(Redisreply, guard)
{
    // Improve test coverage for guard() method.
    string command = "test";
    EXPECT_THROW({
        try
        {
            guard([&]{throw system_error(make_error_code(errc::io_error), "LOADING Redis is loading the dataset in memory");}, command.c_str());
        }
        catch(const std::system_error& e)
        {
            EXPECT_THAT(e.what(), HasSubstr("LOADING Redis is loading the dataset in memory"));
            throw;
        }
    }, std::system_error);

    EXPECT_THROW({
        try
        {
            guard([&]{throw system_error(make_error_code(errc::io_error), "Command failed");}, command.c_str());
        }
        catch(const std::system_error& e)
        {
            EXPECT_THAT(e.what(), HasSubstr("Command failed"));
            throw;
        }
    }, std::system_error);
}
