#include "common/dbconnector.h"
#include "common/producerstatetable.h"
#include "common/consumerstatetable.h"
#include "common/select.h"
#include "common/schema.h"
#include "logger_ut.h"
#include "gtest/gtest.h"
#include <chrono>
#include <thread>
#include <unistd.h>

using namespace std;
using namespace swss;

void setLoglevel(DBConnector& db, const string& key, const string& loglevel)
{
    swss::Table table(&db, CFG_LOGGER_TABLE_NAME);
    FieldValueTuple fv(DAEMON_LOGLEVEL, loglevel);
    std::vector<FieldValueTuple>fieldValues = { fv };
    table.set(key, fieldValues);
}

void clearConfigDB()
{
    DBConnector db("CONFIG_DB", 0);
    RedisReply r(&db, "FLUSHALL", REDIS_REPLY_STATUS);
    r.checkStatusOK();
}

void prioNotify(const string &component, const string &prioStr)
{
    Logger::priorityStringMap.at(prioStr);
}

void checkLoglevel(DBConnector& db, const string& key, const string& loglevel)
{
    std::string key_prefix(CFG_LOGGER_TABLE_NAME);
    key_prefix+="|";
    string redis_key = key_prefix + key;
    auto level = db.hget(redis_key, DAEMON_LOGLEVEL);
    EXPECT_FALSE(level == nullptr);
    if (level != nullptr)
    {
        EXPECT_EQ(*level, loglevel);
    }
}

// The setting thread applies a level set in CONFIG_DB asynchronously
static bool waitForMinPrio(Logger::Priority prio, chrono::milliseconds timeout)
{
    auto deadline = chrono::steady_clock::now() + timeout;
    while (Logger::getMinPrio() != prio)
    {
        if (chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return true;
}

TEST(LOGGER, loglevel)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();

    string key1 = "table1", key2 = "table2", key3 = "table3";

    cout << "Setting log level for table1." << endl;
    Logger::linkToDbNative(key1);

    sleep(1);

    cout << "Checking log level for table1." << endl;
    checkLoglevel(db, key1, "NOTICE");

    cout << "Setting log level for tables." << endl;
    Logger::linkToDb(key2, prioNotify, "NOTICE");
    Logger::linkToDb(key3, prioNotify, "INFO");
    setLoglevel(db, key1, "DEBUG");

    sleep(1);

    cout << "Checking log levels." << endl;
    checkLoglevel(db, key1, "DEBUG");
    checkLoglevel(db, key2, "NOTICE");
    checkLoglevel(db, key3, "INFO");

    // the native logger, table1, takes DEBUG from CONFIG_DB
    EXPECT_TRUE(waitForMinPrio(Logger::SWSS_DEBUG, chrono::seconds(5)))
        << "minimum priority: " << Logger::priorityToString(Logger::getMinPrio());
    EXPECT_TRUE(Logger::isPrioEnabled(Logger::SWSS_DEBUG));

    cout << "Done." << endl;
}

TEST(LOGGER, IsPrioEnabledAndMacroArgsEvaluated)
{
    auto prio = Logger::getMinPrio();
    int calls = 0;
    auto arg = [&calls]() { calls++; return "arg"; };

    Logger::setMinPrio(Logger::SWSS_NOTICE);
    EXPECT_TRUE(Logger::isPrioEnabled(Logger::SWSS_ERROR));
    EXPECT_TRUE(Logger::isPrioEnabled(Logger::SWSS_NOTICE));
    EXPECT_FALSE(Logger::isPrioEnabled(Logger::SWSS_INFO));
    EXPECT_FALSE(Logger::isPrioEnabled(Logger::SWSS_DEBUG));

    // Message macros still evaluate arguments when disabled for backwards
    // compatibility with callers that rely on argument side effects.
    Logger::swssOutputNotify("logger_ut", "STDOUT");
    testing::internal::CaptureStdout();
    SWSS_LOG_DEBUG("disabled_debug_%s", arg());
    SWSS_LOG_INFO("disabled_info_%s", arg());
    auto output = testing::internal::GetCapturedStdout();
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(output.find("disabled_debug_arg"), string::npos);
    EXPECT_EQ(output.find("disabled_info_arg"), string::npos);

    testing::internal::CaptureStdout();
    SWSS_LOG_NOTICE("enabled_notice_%s", arg());
    SWSS_LOG_NOTICE("no arguments");
    output = testing::internal::GetCapturedStdout();
    EXPECT_EQ(calls, 3);
    EXPECT_NE(output.find("enabled_notice_arg"), string::npos);

    Logger::setMinPrio(Logger::SWSS_DEBUG);
    EXPECT_TRUE(Logger::isPrioEnabled(Logger::SWSS_DEBUG));
    testing::internal::CaptureStdout();
    SWSS_LOG_DEBUG("enabled_debug_%s", arg());
    output = testing::internal::GetCapturedStdout();
    EXPECT_EQ(calls, 4);
    EXPECT_NE(output.find("enabled_debug_arg"), string::npos);

    Logger::swssOutputNotify("logger_ut", "SYSLOG");
    Logger::setMinPrio(prio);
}

TEST(LOGGER, ScopeLoggersWriteOnlyAtDebug)
{
    auto prio = Logger::getMinPrio();
    const vector<string> markers = {
        ":> TestBody: enter", ":< TestBody: exit", ":> outOfLine: enter", ":< outOfLine: exit" };
    Logger::swssOutputNotify("logger_ut", "STDOUT");

    // other threads may log too: look for the scopes' messages only
    Logger::setMinPrio(Logger::SWSS_NOTICE);
    testing::internal::CaptureStdout();
    {
        SWSS_LOG_ENTER();
        Logger::ScopeLogger scope(__LINE__, "outOfLine");
    }
    auto output = testing::internal::GetCapturedStdout();
    for (const auto& marker: markers)
    {
        EXPECT_EQ(output.find(marker), string::npos) << marker;
    }

    Logger::setMinPrio(Logger::SWSS_DEBUG);
    testing::internal::CaptureStdout();
    {
        SWSS_LOG_ENTER();
        Logger::ScopeLogger scope(__LINE__, "outOfLine");
    }
    output = testing::internal::GetCapturedStdout();
    for (const auto& marker: markers)
    {
        EXPECT_NE(output.find(marker), string::npos) << marker;
    }

    Logger::swssOutputNotify("logger_ut", "SYSLOG");
    Logger::setMinPrio(prio);
}

TEST(LOGGER, CustomLogObserver)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();

    string key1 = "table1";
    Logger::linkToDb(key1, prioNotify, "NOTICE");
    Logger::restartLogger();

    sleep(1);

    cout << "Checking log level for table1." << endl;
    checkLoglevel(db, key1, "NOTICE");

    cout << "Setting log level for table1." << endl;
    setLoglevel(db, key1, "DEBUG");

    sleep(1);

    cout << "Checking log level for table1." << endl;
    checkLoglevel(db, key1, "DEBUG");
}
