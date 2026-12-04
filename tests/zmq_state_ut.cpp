#include <iostream>
#include <memory>
#include <thread>
#include <algorithm>
#include <deque>
#include <csignal>
#include <unistd.h>
#include <zmq.hpp>
#include <map>
#include "gtest/gtest.h"
#include "common/dbconnector.h"
#include "common/notificationconsumer.h"
#include "common/notificationproducer.h"
#include "common/select.h"
#include "common/selectableevent.h"
#include "common/table.h"
#include "common/zmqserver.h"
#include "common/zmqclient.h"
#include "common/zmqproducerstatetable.h"
#include "common/zmqconsumerstatetable.h"
#include "common/binaryserializer.h"
#include "common/asyncdbupdater.h"
#include "common/schema.h"

using namespace std;
using namespace swss;

#define TEST_DB           "APPL_DB" // Need to test against a DB which uses a colon table name separator due to hardcoding in consumer_table_pops.lua
#define NUMBER_OF_THREADS    (5) // Spawning more than 256 threads causes libc++ to except
#define NUMBER_OF_OPS        (100)
#define MAX_FIELDS       10 // Testing up to 30 fields objects
#define PRINT_SKIP           (10) // Print + for Producer and - for Consumer for every 100 ops
#define MAX_KEYS             (10)       // Testing up to 30 keys objects

static inline string field(int i)
{
    return string("field ") + to_string(i);
}

static inline string value(int i)
{
    if (i == 0) return string(); // empty
    return string("value ") + to_string(i);
}

static inline bool IsDigit(char ch)
{
    return (ch >= '0') && (ch <= '9');
}

static inline int readNumberAtEOL(const string& str)
{
    if (str.empty()) return 0;
    auto pos = find_if(str.begin(), str.end(), IsDigit);
    istringstream is(str.substr(pos - str.begin()));
    int ret;
    is >> ret;
    EXPECT_TRUE((bool)is);
    return ret;
}

static bool allDataReceived = false;

static void producerWorker(string tableName, string endpoint, bool dbPersistence)
{
    DBConnector db(TEST_DB, 0, true);
    ZmqClient client(endpoint, 0);
    ZmqProducerStateTable p(&db, tableName, client, dbPersistence);
    cout << "Producer thread started: " << tableName << endl;

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        vector<FieldValueTuple> fields;
        for (int j = 0; j < MAX_FIELDS; j++)
        {
            FieldValueTuple t(field(j), value(j));
            fields.push_back(t);
        }
        p.set("set_key_" + to_string(i), fields);
    }

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        p.del("del_key_" + to_string(i));
    }

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        std::vector<KeyOpFieldsValuesTuple> vkco;
        vkco.resize(MAX_KEYS);
        for (int j = 0; j < MAX_KEYS; j++)
        {
            auto& kco = vkco[j];
            auto& values = kfvFieldsValues(kco);
            kfvKey(kco) = "batch_set_key_" + to_string(i) + "_" + to_string(j);
            kfvOp(kco) = "SET";
            
            for (int k = 0; k < MAX_FIELDS; k++)
            {
                FieldValueTuple t(field(k), value(k));
                values.push_back(t);
            }
        }

        p.set(vkco);
    }

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        std::vector<std::string> keys;
        for (int j = 0; j < MAX_KEYS; j++)
        {
            keys.push_back("batch_del_key_" + to_string(i) + "_" + to_string(j));
        }

        p.del(keys);
    }

    // wait all data been received by consumer
    while (!allDataReceived)
    {
        sleep(1);
    }

    if (dbPersistence)
    {
        // wait all persist data write to redis
        while (p.dbUpdaterQueueSize() > 0)
        {
            sleep(1);
        }
    }

    cout << "Producer thread ended: " << tableName << endl;
}

// Reusing the same keys as the producerWorker so that the same consumer thread
// can be used.
static void producerBatchWorker(string tableName, string endpoint, bool dbPersistence)
{
    DBConnector db(TEST_DB, 0, true);
    ZmqClient client(endpoint, 0);
    ZmqProducerStateTable p(&db, tableName, client, dbPersistence);
    cout << "Producer thread started: " << tableName << endl;
    std::vector<KeyOpFieldsValuesTuple> kcos;

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        vector<FieldValueTuple> fields;
        for (int j = 0; j < MAX_FIELDS; j++)
        {
            FieldValueTuple t(field(j), value(j));
            fields.push_back(t);
        }
        kcos.push_back(KeyOpFieldsValuesTuple("set_key_" + to_string(i), SET_COMMAND, fields));
    }

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        kcos.push_back(KeyOpFieldsValuesTuple("del_key_" + to_string(i), DEL_COMMAND, vector<FieldValueTuple>{}));
    }

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        for (int j = 0; j < MAX_KEYS; j++)
        {
            vector<FieldValueTuple> fields;
            for (int k = 0; k < MAX_FIELDS; k++)
            {
                FieldValueTuple t(field(k), value(k));
                fields.push_back(t);
            }
            kcos.push_back(KeyOpFieldsValuesTuple("batch_set_key_" + to_string(i) + "_" + to_string(j), SET_COMMAND, fields));
        }
    }

    for (int i = 0; i < NUMBER_OF_OPS; i++)
    {
        for (int j = 0; j < MAX_KEYS; j++)
        {
            kcos.push_back(KeyOpFieldsValuesTuple("batch_del_key_" + to_string(i) + "_" + to_string(j), DEL_COMMAND, vector<FieldValueTuple>{}));
        }
    }

    p.send(kcos);

    // wait all data been received by consumer
    while (!allDataReceived)
    {
        sleep(1);
    }

    if (dbPersistence)
    {
        // wait all persist data write to redis
        while (p.dbUpdaterQueueSize() > 0)
        {
            sleep(1);
        }
    }

    cout << "Producer thread ended: " << tableName << endl;
}

// variable used by consumer worker
static int setCount = 0;
static int delCount = 0;
static int batchSetCount = 0;
static int batchDelCount = 0;
    
static void consumerWorker(string tableName, string endpoint, bool dbPersistence)
{
    cout << "Consumer thread started: " << tableName << endl;
    
    DBConnector db(TEST_DB, 0, true);
    ZmqServer server(endpoint);
    ZmqConsumerStateTable c(&db, tableName, server, 128, 0, dbPersistence);
    Select cs;
    cs.addSelectable(&c);

    //validate received data
    Selectable *selectcs;
    std::deque<KeyOpFieldsValuesTuple> vkco;
    int ret = 0;

    while (setCount < NUMBER_OF_THREADS * NUMBER_OF_OPS
            || delCount < NUMBER_OF_THREADS * NUMBER_OF_OPS
            || batchSetCount < NUMBER_OF_THREADS * NUMBER_OF_OPS * MAX_KEYS
            || batchDelCount < NUMBER_OF_THREADS * NUMBER_OF_OPS * MAX_KEYS)
    {
        if ((ret = cs.select(&selectcs, 10, true)) == Select::OBJECT)
        {
            c.pops(vkco);
            while (!vkco.empty())
            {
                auto &kco = vkco.front();
                auto key = kfvKey(kco);
                auto op = kfvOp(kco);
                auto fvs = kfvFieldsValues(kco);

                if (key.rfind("batch_set_key_", 0) == 0)
                {
                    EXPECT_EQ(fvs.size(), MAX_FIELDS);
                    batchSetCount++;
                }
                else if (key.rfind("set_key_", 0) == 0)
                {
                    EXPECT_EQ(fvs.size(), MAX_FIELDS);
                    setCount++;
                }
                else if (key.rfind("batch_del_key_", 0) == 0)
                {
                    EXPECT_EQ(fvs.size(), 0);
                    batchDelCount++;
                }
                else if (key.rfind("del_key_", 0) == 0)
                {
                    EXPECT_EQ(fvs.size(), 0);
                    delCount++;
                }

                vkco.pop_front();
            }
        }
    }

    // Wait for some time to write into the DB.
    sleep(3);

    allDataReceived = true;

    if (dbPersistence)
    {
        // wait all persist data write to redis
        while (c.dbUpdaterQueueSize() > 0)
        {
            sleep(1);
        }
    }

    cout << "Consumer thread ended: " << tableName << endl;
}

static void testMethod(bool producerPersistence)
{
    std::string testTableName = "ZMQ_PROD_CONS_UT";
    std::string pushEndpoint = "tcp://localhost:1234";
    std::string pullEndpoint = "tcp://*:1234";
    thread *producerThreads[NUMBER_OF_THREADS];

    // reset receive data counter
    setCount = 0;
    delCount = 0;
    batchSetCount = 0;
    batchDelCount = 0;
    allDataReceived = false;

    // start consumer first, SHM can only have 1 consumer per table.
    thread *consumerThread = new thread(consumerWorker, testTableName, pullEndpoint, !producerPersistence);

    // Wait for the consumer to start.
    sleep(1);

    cout << "Starting " << NUMBER_OF_THREADS << " producers" << endl;
    /* Starting the producer before the producer */
    for (int i = 0; i < NUMBER_OF_THREADS; i++)
    {
        producerThreads[i] = new thread(producerWorker, testTableName, pushEndpoint, producerPersistence);
    }

    cout << "Done. Waiting for all job to finish " << NUMBER_OF_OPS << " jobs." << endl;
    for (int i = 0; i < NUMBER_OF_THREADS; i++)
    {
        producerThreads[i]->join();
        delete producerThreads[i];
    }

    consumerThread->join();
    delete consumerThread;

    EXPECT_EQ(setCount, NUMBER_OF_THREADS * NUMBER_OF_OPS);
    EXPECT_EQ(delCount, NUMBER_OF_THREADS * NUMBER_OF_OPS);
    EXPECT_EQ(batchSetCount, NUMBER_OF_THREADS * NUMBER_OF_OPS * MAX_KEYS);
    EXPECT_EQ(batchDelCount, NUMBER_OF_THREADS * NUMBER_OF_OPS * MAX_KEYS);

    // check presist data in redis
    DBConnector db(TEST_DB, 0, true);
    Table table(&db, testTableName);
    std::vector<std::string> keys;
    table.getKeys(keys);
    setCount = 0;
    batchSetCount = 0;
    for (string& key : keys)
    {
        if (key.rfind("batch_set_key_", 0) == 0)
        {
            batchSetCount++;
        }
        else if (key.rfind("set_key_", 0) == 0)
        {
            setCount++;
        }
    }
    EXPECT_EQ(setCount, NUMBER_OF_OPS);
    EXPECT_EQ(batchSetCount, NUMBER_OF_OPS * MAX_KEYS);

    cout << endl << "Done." << endl;
}

static void testBatchMethod(bool producerPersistence)
{
    std::string testTableName = "ZMQ_PROD_CONS_UT";
    std::string pushEndpoint = "tcp://localhost:1234";
    std::string pullEndpoint = "tcp://*:1234";
    thread *producerThreads[NUMBER_OF_THREADS];

    // reset receive data counter
    setCount = 0;
    delCount = 0;
    batchSetCount = 0;
    batchDelCount = 0;
    allDataReceived = false;

    // start consumer first, SHM can only have 1 consumer per table.
    thread *consumerThread = new thread(consumerWorker, testTableName, pullEndpoint, !producerPersistence);

    // Wait for the consumer to start.
    sleep(1);

    cout << "Starting " << NUMBER_OF_THREADS << " producers" << endl;
    /* Starting the producer before the producer */
    for (int i = 0; i < NUMBER_OF_THREADS; i++)
    {
        producerThreads[i] = new thread(producerBatchWorker, testTableName, pushEndpoint, producerPersistence);
    }

    cout << "Done. Waiting for all job to finish " << NUMBER_OF_OPS << " jobs." << endl;
    for (int i = 0; i < NUMBER_OF_THREADS; i++)
    {
        producerThreads[i]->join();
        delete producerThreads[i];
    }

    consumerThread->join();
    delete consumerThread;

    EXPECT_EQ(setCount, NUMBER_OF_THREADS * NUMBER_OF_OPS);
    EXPECT_EQ(delCount, NUMBER_OF_THREADS * NUMBER_OF_OPS);
    EXPECT_EQ(batchSetCount, NUMBER_OF_THREADS * NUMBER_OF_OPS * MAX_KEYS);
    EXPECT_EQ(batchDelCount, NUMBER_OF_THREADS * NUMBER_OF_OPS * MAX_KEYS);

    // check presist data in redis
    DBConnector db(TEST_DB, 0, true);
    Table table(&db, testTableName);
    std::vector<std::string> keys;
    table.getKeys(keys);
    setCount = 0;
    batchSetCount = 0;
    for (string& key : keys)
    {
        if (key.rfind("batch_set_key_", 0) == 0)
        {
            batchSetCount++;
        }
        else if (key.rfind("set_key_", 0) == 0)
        {
            setCount++;
        }
    }
    EXPECT_EQ(setCount, NUMBER_OF_OPS);
    EXPECT_EQ(batchSetCount, NUMBER_OF_OPS * MAX_KEYS);
    
    cout << endl << "Done." << endl;
}

TEST(ZmqConsumerStateTable, test)
{
    // test with persist by consumer
    testMethod(false);
}

TEST(ZmqProducerStateTable, test)
{
    // test with persist by producer
    testMethod(true);
}

TEST(ZmqConsumerStateTableBatch, test)
{
    // test with persist by consumer
    testBatchMethod(false);
}

TEST(ZmqProducerStateTableBatch, test)
{
    // test with persist by producer
    testBatchMethod(true);
}

TEST(ZmqConsumerStateTableBatchBufferOverflow, test)
{
    std::string testTableName = "ZMQ_PROD_CONS_UT";
    std::string pushEndpoint = "tcp://localhost:1234";

    DBConnector db(TEST_DB, 0, true);
    ZmqClient client(pushEndpoint, 0);
    ZmqProducerStateTable p(&db, testTableName, client, true);

    // Send a large message and expect exception thrown.
    std::vector<KeyOpFieldsValuesTuple> kcos;
    for (int i = 0; i <= MQ_RESPONSE_MAX_COUNT; i++)
    {
        kcos.push_back(KeyOpFieldsValuesTuple("key", DEL_COMMAND, vector<FieldValueTuple>{}));
    }
    EXPECT_ANY_THROW(p.send(kcos));
}

TEST(ZmqClientSendPathCounters, blipAbsorberExhaustionCountsEagainAndClampsBackoff)
{
    // A peerless PUSH socket buffers locally up to SNDHWM, then EAGAINs
    // deterministically once full (no peer ever drains it) — lets us assert
    // exact counters without timing dependence. Per-process ipc endpoint avoids
    // path collisions across parallel runs.
    std::string deadEndpoint = "ipc:///tmp/zmqclient_ut_mute_" + std::to_string(getpid());
    ZmqClient client(deadEndpoint, 0);

    std::vector<KeyOpFieldsValuesTuple> kcos;
    kcos.push_back(KeyOpFieldsValuesTuple("k0", SET_COMMAND,
                   std::vector<FieldValueTuple>{FieldValueTuple("f0", "v0")}));

    EXPECT_EQ(client.getSendEagainTotal(), 0u);
    EXPECT_EQ(client.getSendBlipAbsorbedTotal(), 0u);
    EXPECT_EQ(client.getSendBackoffMaxMs(), 0u);

    // Phase 1 — fill the buffer (single attempt, zero backoff): the overflowing
    // send throws after exactly one EAGAIN.
    client.setSendRetryConfig(0, 0);
    bool bufferFull = false;
    for (int i = 0; i < MQ_WATERMARK * 2; ++i)
    {
        try
        {
            client.sendMsg(TEST_DB, "SEND_PATH_COUNTER_UT", kcos);
        }
        catch (const std::system_error&)
        {
            bufferFull = true;
            break;
        }
    }
    ASSERT_TRUE(bufferFull);
    EXPECT_EQ(client.getSendEagainTotal(), 1u);
    EXPECT_EQ(client.getSendBlipAbsorbedTotal(), 0u);
    EXPECT_EQ(client.getSendBackoffMaxMs(), 0u);

    // Phase 2 — buffer stays saturated: one capped sendMsg() makes
    // (maxRetries + 1) attempts, each counted, then throws. Exercises the eagain
    // counter, the caller backoff cap, and the overflow guard.
    const int maxRetries = 3;
    const int maxBackoffMs = 5;
    client.setSendRetryConfig(maxRetries, maxBackoffMs);
    EXPECT_THROW(client.sendMsg(TEST_DB, "SEND_PATH_COUNTER_UT", kcos), std::system_error);

    EXPECT_EQ(client.getSendEagainTotal(), static_cast<uint64_t>(1 + maxRetries + 1));
    EXPECT_EQ(client.getSendBlipAbsorbedTotal(), 0u);
    EXPECT_EQ(client.getSendBackoffMaxMs(), static_cast<uint64_t>(maxBackoffMs));
}

TEST(ZmqClientSendPathCounters, defaultCountersStartZeroAndAccessorsLink)
{
    // Counters read zero before any send and the appended accessors link.
    std::string endpoint = "ipc:///tmp/zmqclient_ut_default_" + std::to_string(getpid());
    ZmqClient client(endpoint, 0);
    EXPECT_EQ(client.getSendEagainTotal(), 0u);
    EXPECT_EQ(client.getSendBlipAbsorbedTotal(), 0u);
    EXPECT_EQ(client.getSendBackoffMaxMs(), 0u);
}

TEST(ZmqProducerStateTableDeleteAfterSend, test)
{
    std::string testTableName = "ZMQ_PROD_DELETE_UT";
    std::string pushEndpoint = "tcp://localhost:1234";
    std::string pullEndpoint = "tcp://*:1234";
    std::string testKey = "testKey";

    ZmqServer server(pullEndpoint);

    DBConnector db(TEST_DB, 0, true);
    ZmqClient client(pushEndpoint, 0);

    auto *p = new ZmqProducerStateTable(&db, testTableName, client, true);
    std::vector<FieldValueTuple> values;
    FieldValueTuple t("test", "test");
    values.push_back(t);
    p->set(testKey,values);
    delete p;

    sleep(1);

    Table table(&db, testTableName);
    std::vector<std::string> keys;
    table.getKeys(keys);
    EXPECT_EQ(keys.front(), testKey);
}

static bool zmq_done = false;

static void zmqConsumerWorker(string tableName, string endpoint)
{
  cout << "Consumer thread started: " << tableName << endl;
  DBConnector db(TEST_DB, 0, true);
  ZmqServer server(endpoint, "", false, true);
  ZmqConsumerStateTable c(&db, tableName, server, 128, 0, false);
  Select cs;
  cs.addSelectable(&c);

  // validate received data
  Selectable* selectcs;
  std::deque<KeyOpFieldsValuesTuple> vkco;
  int ret = 0;

  while (!zmq_done) {
    ret = cs.select(&selectcs, 10, true);
    if (ret == Select::OBJECT) {
      c.pops(vkco);
      std::vector<swss::KeyOpFieldsValuesTuple> values;
      values.push_back(KeyOpFieldsValuesTuple{
          "k", SET_COMMAND,
          std::vector<FieldValueTuple>{FieldValueTuple{"f", "v"}}});
      server.sendMsg(TEST_DB, tableName, values);
    }
  }

  allDataReceived = true;
  cout << "Consumer thread ended: " << tableName << endl;
}

TEST(ZmqOneToOneSync, test)
{
  std::string testTableName = "ZMQ_PROD_CONS_UT";
  std::string pushEndpoint = "tcp://localhost:1234";
  std::string pullEndpoint = "tcp://*:1234";
  // start consumer first, SHM can only have 1 consumer per table.
  thread* consumerThread =
      new thread(zmqConsumerWorker, testTableName, pullEndpoint);
  // Wait for the consumer to be ready.
  sleep(1);

  DBConnector db(TEST_DB, 0, true);
  ZmqClient client(pushEndpoint, 3000);
  ZmqProducerStateTable p(&db, testTableName, client, false);
  std::vector<KeyOpFieldsValuesTuple> kcos;
  kcos.push_back(KeyOpFieldsValuesTuple{
      "k", SET_COMMAND,
      std::vector<FieldValueTuple>{FieldValueTuple{"f", "v"}}});
  std::vector<std::shared_ptr<KeyOpFieldsValuesTuple>> kcos_p;

  std::string dbName, tableName;
  for (int i = 0; i < 3; ++i) {
    p.send(kcos);
    ASSERT_TRUE(p.wait(dbName, tableName, kcos_p));
    EXPECT_EQ(dbName, TEST_DB);
    EXPECT_EQ(tableName, testTableName);
    ASSERT_EQ(kcos_p.size(), 1);
    EXPECT_EQ(kfvKey(*kcos_p[0]), "k");
    EXPECT_EQ(kfvOp(*kcos_p[0]), SET_COMMAND);
    std::vector<FieldValueTuple> cos =
        std::vector<FieldValueTuple>{FieldValueTuple{"f", "v"}};
    EXPECT_EQ(kfvFieldsValues(*kcos_p[0]), cos);
  }

  zmq_done = true;
  consumerThread->join();
  delete consumerThread;
}

TEST(ZmqOneToOneSyncClientError, test)
{
  std::string testTableName = "ZMQ_PROD_CONS_UT";
  std::string pushEndpoint = "tcp://localhost:1234";
  DBConnector db(TEST_DB, 0, true);
  ZmqClient client(pushEndpoint, 3000);
  ZmqProducerStateTable p(&db, testTableName, client, true);
  std::vector<KeyOpFieldsValuesTuple> kcos;
  kcos.push_back(
      KeyOpFieldsValuesTuple{"k", SET_COMMAND, std::vector<FieldValueTuple>{}});
  std::vector<std::shared_ptr<KeyOpFieldsValuesTuple>> kcos_p;
  std::string dbName, tableName;
  p.send(kcos);
  // Wait will timeout without server reply.
  EXPECT_FALSE(p.wait(dbName, tableName, kcos_p));
  // Send will return error without server reply.
  EXPECT_THROW(p.send(kcos), std::system_error);
}

TEST(ZmqOneToOneSyncServerError, test)
{
  std::string testTableName = "ZMQ_PROD_CONS_UT";
  std::string pullEndpoint = "tcp://*:1234";

  DBConnector db(TEST_DB, 0, true);
  ZmqServer server(pullEndpoint, "", false, true);
  ZmqConsumerStateTable c(&db, testTableName, server);

  std::vector<swss::KeyOpFieldsValuesTuple> values;
  values.push_back(KeyOpFieldsValuesTuple{
      "k", SET_COMMAND,
      std::vector<FieldValueTuple>{FieldValueTuple{"f", "v"}}});
  // Send will return error without client request.
  EXPECT_THROW(server.sendMsg(TEST_DB, testTableName, values),
               std::system_error);
}

static void zmqConsumerOneToOneSyncWorker(string tableName, string endpoint)
{
  cout << "Consumer thread started: " << tableName << endl;
  DBConnector db(TEST_DB, 0, true);
  ZmqServer server(endpoint, "", false, true);
  ZmqConsumerStateTable c(&db, tableName, server, 128, 0, false);
  Select cs;
  cs.addSelectable(&c);

  // validate received data
  Selectable* selectcs;
  std::deque<KeyOpFieldsValuesTuple> vkco;
  int ret = 0;

  int end_loop = 0;

  while (!end_loop) {
    ret = cs.select(&selectcs, 10, true);
    if (ret == Select::OBJECT) {
      c.pops(vkco);
      std::vector<swss::KeyOpFieldsValuesTuple> values;
      values.push_back(KeyOpFieldsValuesTuple{
          "k", SET_COMMAND,
          std::vector<FieldValueTuple>{FieldValueTuple{"f", "v"}}});

      for(int i = 0; i <= 200; i++) {
          try {
              server.sendMsg(TEST_DB, tableName, values);
          } catch(...)
          {
              break;
          }
      }
      end_loop = 1;
    }
  }

  cout << "Consumer thread ended: " << tableName << endl;
}

TEST(ZmqClientCleanupDuringSync, test)
{
  std::string testTableName = "ZMQ_PROD_CONS_UT";
  std::string pushEndpoint = "tcp://localhost:1234";
  std::string pullEndpoint = "tcp://*:1234";
  // start consumer first, SHM can only have 1 consumer per table.
  thread* consumerThread =
      new thread(zmqConsumerOneToOneSyncWorker, testTableName, pullEndpoint);
  // Wait for the consumer to be ready.
  sleep(1);

  DBConnector db(TEST_DB, 0, true);
  ZmqClient *client = new ZmqClient(pushEndpoint, 3000);
  ZmqProducerStateTable p(&db, testTableName, *client, false);
  std::vector<KeyOpFieldsValuesTuple> kcos;
  kcos.push_back(KeyOpFieldsValuesTuple{
      "k", SET_COMMAND,
      std::vector<FieldValueTuple>{FieldValueTuple{"f", "v"}}});

  p.send(kcos);
  delete client;
  sleep(1);

  consumerThread->join();
  delete consumerThread;
}

TEST(ZmqServerTest, DefaultInitializer)
{
    std::string endpoint = "tcp://127.0.0.1:5555";
    std::string vrf = "";
    bool lazyBind = false;

    ZmqServer server(endpoint, vrf, lazyBind);
    SUCCEED();
}

TEST(ZmqOneToOneSyncSendError, test)
{
    const std::string endpoint = "tcp://127.0.0.1:5568";
    const std::string vrf = "";
    ZmqServer server(endpoint, vrf);
    std::vector<swss::KeyOpFieldsValuesTuple> values;
    values.push_back(KeyOpFieldsValuesTuple{"k", "SET", {{"f", "v"}}});

    for (int i = 0; i < 100; ++i)
    {
        try
        {
            server.sendMsg("DB", "TABLE", values);
        }
        catch (const std::system_error& e)
        {
            break;
        }
    }
}

void signal_handler(int sig) {}

TEST(ZmqClientTest, HandlesEINTRInWait)
{
    signal(SIGALRM, signal_handler);
    ZmqClient client("tcp://127.0.0.1:8100", 5000); // 5s timeout
    // Trigger alarm in 100ms while client is likely polling
    alarm(1);
    std::string db, table;
    std::vector<std::shared_ptr<swss::KeyOpFieldsValuesTuple>> kcos;
    // Should survive EINTR and eventually return false on true timeout
    bool result = client.wait(db, table, kcos);
    EXPECT_FALSE(result);
}

TEST(ZmqServerTest, TriggerEAGAINOnFullBuffer)
{
    // PUSH socket without a PULL client will eventually hit High Water Mark
    ZmqServer server("tcp://127.0.0.1:8200", "", true, false);
    server.bind();
    std::vector<swss::KeyOpFieldsValuesTuple> data = {};
    // Rapidly send messages to fill the buffer (default HWM is 1000)
    for (int i = 0; i < 2000; ++i)
    {
        try
        {
            server.sendMsg("db", "table", data);
        }
        catch (...)
        {
            // Eventually hits the EAGAIN branch in sendMsg
            SUCCEED();
        }
    }
}

void my_test_handler(int sig)
{
    SWSS_LOG_NOTICE("Signal %d caught, interrupting ZMQ", sig);
}

TEST(ZmqServerTest, HandlesETERMDuringSend)
{
    // Register the handler
    struct sigaction sa;
    sa.sa_handler = my_test_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGUSR1, &sa, NULL);

    ZmqServer server("tcp://127.0.0.1:8100", "", true, true);
    server.bind();

    std::thread interruptor([&]() {
        usleep(50000);
        raise(SIGUSR1); // This now interrupts zmq_send instead of killing the process
    });

    std::vector<swss::KeyOpFieldsValuesTuple> data;
    // This will enter the loop, get interrupted, hit the EINTR branch,
    // and retry immediately because retry_delay becomes 0.
    try
    {
        server.sendMsg("db", "table", data);
    }
    catch (...)
    {
        // Expected to eventually throw io_error after MQ_MAX_RETRY
        SWSS_LOG_INFO("Handling catch()");
    }

    interruptor.join();
}

TEST(ZmqServerLazzyBind, test)
{
    std::string testTableName = "ZMQ_PROD_CONS_UT";
    std::string pushEndpoint = "tcp://localhost:1234";
    std::string pullEndpoint = "tcp://*:1234";
    DBConnector db(TEST_DB, 0, true);
    ZmqClient client(pushEndpoint, 0);
    ZmqProducerStateTable p(&db, testTableName, client, true);
    std::vector<KeyOpFieldsValuesTuple> kcos;
    auto testKey = "testkey";
    kcos.push_back(KeyOpFieldsValuesTuple{testKey, SET_COMMAND, std::vector<FieldValueTuple>{}});
    std::vector<std::shared_ptr<KeyOpFieldsValuesTuple>> kcosPtr;
    p.send(kcos);

    // initialize ZMQ server with lazzy bind
    DBConnector server_db(TEST_DB, 0, true);
    ZmqServer server(pullEndpoint, "", true, false);
    ZmqConsumerStateTable c(&db, testTableName, server, 128, 0, false);
    server.bind();

    std::deque<KeyOpFieldsValuesTuple> vkco;
    int received = 0;
    while (received < 1)
    {
        c.pops(vkco);
        while (!vkco.empty())
        {
            auto &kco = vkco.front();
            auto key = kfvKey(kco);
            auto op = kfvOp(kco);
            auto fvs = kfvFieldsValues(kco);

            EXPECT_EQ(key, testKey);

            received += 1;
            vkco.pop_front();
        }
    }

    EXPECT_EQ(received, 1);
}

// Parameterized test structure for ZmqConsumerStateTablePopSize
struct PopSizeTestParams
{
    int batchSize;
    int numElements;
    int expectedPopCount;
    vector<int> expectedSizes;
};

class ZmqConsumerStateTablePopSize : public ::testing::TestWithParam<PopSizeTestParams>
{
};

TEST_P(ZmqConsumerStateTablePopSize, test)
{
    auto params = GetParam();
    std::string testTableName = "ZMQ_BATCH_SIZE_UT";
    std::string pushEndpoint = "tcp://localhost:1235";
    std::string pullEndpoint = "tcp://*:1235";
    int popCount = 0;
    vector<int> recvdSizes;

    // Start consumer first
    thread *consumerThread = new thread([&]() {
        cout << "Consumer thread started" << endl;
        DBConnector db(TEST_DB, 0, true);
        ZmqServer server(pullEndpoint, "", false, false);
        Selectable* c = new ZmqConsumerStateTable(&db, testTableName, server, params.batchSize, 0, false);
        Select cs;
        cs.addSelectable(c);

        Selectable *selectcs;
        std::deque<KeyOpFieldsValuesTuple> vkco;

        const auto timeout = std::chrono::seconds(15);
        auto startTime = std::chrono::steady_clock::now();

        while (popCount < params.expectedPopCount && (std::chrono::steady_clock::now() - startTime < timeout))
        {
            cout << "Entering select" << endl;
            if (cs.select(&selectcs, 1000, true) == Select::OBJECT)
            {
                ((ZmqConsumerStateTable*)c)->pops(vkco);
                cout << "pops: " << vkco.size() << endl;
                recvdSizes.push_back((int)vkco.size());
                popCount++;
                vkco.clear();
            }
        }
        delete c;
    });

    // Wait for consumer to start
    sleep(1);

    // Producer sends elements
    DBConnector db(TEST_DB, 0, true);
    ZmqClient client(pushEndpoint, 0);
    ZmqProducerStateTable p(&db, testTableName, client, false);

    std::vector<KeyOpFieldsValuesTuple> kcos;
    for (int i = 0; i < params.numElements; i++)
    {
        kcos.push_back(KeyOpFieldsValuesTuple{
            "key_" + to_string(i),
            SET_COMMAND,
            std::vector<FieldValueTuple>{FieldValueTuple{"field", "value"}}
        });
    }
    p.send(kcos);
    cout << "Producer sent " << kcos.size() << " elements" << endl;

    consumerThread->join();
    delete consumerThread;

    cout << "Consumer thread joined" << endl;
    EXPECT_EQ(popCount, params.expectedPopCount) << "popCount: " << popCount << ", expected: " << params.expectedPopCount;
    for (int i = 0; i < popCount; i++)
    {
        EXPECT_EQ(recvdSizes[i], params.expectedSizes[i]) << "recvdSizes[" << i << "]: " << recvdSizes[i] << ", expected: " << params.expectedSizes[i];
    }
}

INSTANTIATE_TEST_CASE_P(
    BatchSizeTests,
    ZmqConsumerStateTablePopSize,
    ::testing::Values(
        PopSizeTestParams{40, 150, 4, {40, 40, 40, 30}},
        PopSizeTestParams{-1, 384, 3, {128, 128, 128}}
    )
);

// Destroying the AsyncDBUpdater joins its writer thread, which drains the
// queue before exiting, so all queued writes are committed once the object
// goes out of scope.
static std::map<std::string, std::string> readFields(Table &table, const std::string &key)
{
    std::vector<FieldValueTuple> values;
    table.get(key, values);
    return std::map<std::string, std::string>(values.begin(), values.end());
}


// HSET_COMMAND updates only the supplied fields and leaves the rest of the
// object in place.
TEST(AsyncDBUpdater, HsetCommandMergesFields)
{
    DBConnector db(TEST_DB, 0, true);
    Table table(&db, "ASYNC_DB_UPDATER_UT");
    table.del("key");
    table.set("key", std::vector<FieldValueTuple>{{"a", "1"}, {"b", "2"}});

    {
        AsyncDBUpdater updater(&db, "ASYNC_DB_UPDATER_UT");
        updater.update(std::make_shared<KeyOpFieldsValuesTuple>(
            "key", HSET_COMMAND, std::vector<FieldValueTuple>{{"a", "9"}}));
    }

    auto fields = readFields(table, "key");
    EXPECT_EQ(fields["a"], "9");
    EXPECT_EQ(fields["b"], "2");

    table.del("key");
}

// SET_COMMAND replaces the whole key: fields absent from the update are
// removed. This is the semantics the ZMQ producer/consumer tables rely on.
TEST(AsyncDBUpdater, SetCommandReplacesKey)
{
    DBConnector db(TEST_DB, 0, true);
    Table table(&db, "ASYNC_DB_UPDATER_UT");
    table.del("key");
    table.set("key", std::vector<FieldValueTuple>{{"a", "1"}, {"b", "2"}});

    {
        AsyncDBUpdater updater(&db, "ASYNC_DB_UPDATER_UT");
        updater.update(std::make_shared<KeyOpFieldsValuesTuple>(
            "key", SET_COMMAND, std::vector<FieldValueTuple>{{"a", "9"}}));
    }

    auto fields = readFields(table, "key");
    EXPECT_EQ(fields["a"], "9");
    EXPECT_EQ(fields.count("b"), 0u);

    table.del("key");
}

static std::shared_ptr<KeyOpFieldsValuesTuple> makeOp(const std::string &key, const std::string &op,
                                                      const std::vector<FieldValueTuple> &values = {})
{
    return std::make_shared<KeyOpFieldsValuesTuple>(key, op, values);
}

// Pauses Redis writes and waits until the updater's writer thread is stuck
// flushing an update to `key`, so that later updates stay queued until
// unpauseWrites(). Returns with two updates to `key` queued: the stuck one and
// a newer one.
static void blockWriter(DBConnector &db, AsyncDBUpdater &updater, const std::string &key)
{
    RedisReply(&db, "CLIENT PAUSE 10000 WRITE", REDIS_REPLY_STATUS).checkStatusOK();

    // Updates to one key merge while queued: a second one only adds to the
    // queue once the writer has taken the first.
    for (int i = 0; i < 5000 && updater.queueSize() < 2; i++)
    {
        updater.update(makeOp(key, SET_COMMAND, {{"f", "v"}}));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(updater.queueSize(), 2u);
}

static void unpauseWrites(DBConnector &db)
{
    RedisReply(&db, "CLIENT UNPAUSE", REDIS_REPLY_STATUS).checkStatusOK();
}

// Updates to a key that wait behind a busy writer are merged into one, and the
// key ends up as if each update had been written in order.
TEST(AsyncDBUpdater, QueuedUpdatesToAKeyAreMerged)
{
    struct Case
    {
        std::string key;
        std::vector<std::pair<std::string, std::vector<FieldValueTuple>>> ops;
        std::map<std::string, std::string> expected;
    };
    // Every key starts as {old: 0}.
    const std::vector<Case> cases = {
        {"set_hset", {{SET_COMMAND, {{"a", "1"}, {"b", "1"}}}, {HSET_COMMAND, {{"b", "2"}, {"c", "2"}}}},
         {{"a", "1"}, {"b", "2"}, {"c", "2"}}},
        {"set_del", {{SET_COMMAND, {{"a", "1"}}}, {DEL_COMMAND, {}}}, {}},
        {"del_hset", {{DEL_COMMAND, {}}, {HSET_COMMAND, {{"a", "1"}}}}, {{"a", "1"}}},
        {"hset_hset", {{HSET_COMMAND, {{"a", "1"}, {"b", "1"}}}, {HSET_COMMAND, {{"b", "2"}}}},
         {{"old", "0"}, {"a", "1"}, {"b", "2"}}},
        {"del_set", {{DEL_COMMAND, {}}, {SET_COMMAND, {{"a", "1"}}}}, {{"a", "1"}}},
        {"hset_set", {{HSET_COMMAND, {{"a", "1"}}}, {SET_COMMAND, {{"b", "2"}}}}, {{"b", "2"}}},
        {"hset_del", {{HSET_COMMAND, {{"a", "1"}}}, {DEL_COMMAND, {}}}, {}},
        {"set_hset_del_hset", {{SET_COMMAND, {{"a", "1"}}}, {HSET_COMMAND, {{"b", "2"}}}, {DEL_COMMAND, {}},
                               {HSET_COMMAND, {{"c", "3"}}}},
         {{"c", "3"}}},
    };

    DBConnector db(TEST_DB, 0, true);
    Table table(&db, "ASYNC_DB_UPDATER_UT");
    for (const auto &c : cases)
    {
        table.del(c.key);
        table.set(c.key, std::vector<FieldValueTuple>{{"old", "0"}});
    }

    {
        AsyncDBUpdater updater(&db, "ASYNC_DB_UPDATER_UT");
        blockWriter(db, updater, "blocker");

        for (const auto &c : cases)
        {
            for (const auto &op : c.ops)
            {
                updater.update(makeOp(c.key, op.first, op.second));
            }
        }
        // The two blocker updates, plus one per key.
        EXPECT_EQ(updater.queueSize(), 2 + cases.size());

        unpauseWrites(db);
    }

    for (const auto &c : cases)
    {
        EXPECT_EQ(readFields(table, c.key), c.expected) << c.key;
        table.del(c.key);
    }
    table.del("blocker");
}

// While the writer is busy, flapping a few keys many times queues one update
// per key rather than one per flap, and the DB ends with the last flap.
TEST(AsyncDBUpdater, QueueIsBoundedByKeys)
{
    const int keys = 8;
    const int flaps = 500;

    DBConnector db(TEST_DB, 0, true);
    Table table(&db, "ASYNC_DB_UPDATER_UT");

    AsyncDBUpdater updater(&db, "ASYNC_DB_UPDATER_UT");
    blockWriter(db, updater, "blocker");

    size_t maxQueueSize = 0;
    for (int f = 0; f < flaps; f++)
    {
        for (int k = 0; k < keys; k++)
        {
            const std::string key = "route" + to_string(k);
            updater.update(makeOp(key, DEL_COMMAND));
            updater.update(makeOp(key, SET_COMMAND, {{"nexthop", "10.0.0." + to_string(f)}, {"ifname", "Ethernet0"}}));
            maxQueueSize = std::max(maxQueueSize, updater.queueSize());
        }
    }
    // The two blocker updates, plus one per key.
    EXPECT_EQ(maxQueueSize, 2u + keys);

    unpauseWrites(db);
    for (int i = 0; i < 10000 && updater.queueSize() > 0; i++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(updater.queueSize(), 0u);

    for (int k = 0; k < keys; k++)
    {
        const std::string key = "route" + to_string(k);
        std::map<std::string, std::string> expected = {{"nexthop", "10.0.0." + to_string(flaps - 1)}, {"ifname", "Ethernet0"}};
        EXPECT_EQ(readFields(table, key), expected) << key;
        table.del(key);
    }
    table.del("blocker");
}
