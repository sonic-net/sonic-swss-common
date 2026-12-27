#include "common/dbconnector.h"
#include "common/producerstatetable.h"
#include "common/consumerstatetable.h"
#include "common/select.h"
#include "common/schema.h"
#include "common/loglevel.h"
#include "logger_ut.h"
#include "gtest/gtest.h"
#include <unistd.h>
using namespace swss;

// Runs swssloglevel and returns what it printed to stdout.
template <size_t N>
static std::string runLoglevel(char* (&argv)[N], int expected = EXIT_SUCCESS)
{
    optind = 0;
    testing::internal::CaptureStdout();
    int rc = swssloglevel(N, argv);
    std::string printed = testing::internal::GetCapturedStdout();
    EXPECT_EQ(rc, expected) << printed;
    return printed;
}

// Death-test body: usage() prints to stdout, and EXPECT_EXIT matches stderr.
template <size_t N>
static void swssloglevelToStderr(char* (&argv)[N])
{
    optind = 0;
    dup2(STDERR_FILENO, STDOUT_FILENO);
    swssloglevel(N, argv);
}

// -p prints each component padded to 30 columns, then its level.
static std::string line(const std::string& key, const std::string& level)
{
    return key + std::string(30 - key.size(), ' ') + level + "\n";
}

TEST(LOGLEVEL, loglevel)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();

    std::string key1 = "table1", key2 = "table2", key3 = "SAI_API_table3";

    std::cout << "Setting log level NOTICE for table1." << std::endl;
    setLoglevel(db, key1, "NOTICE");
    std::cout << "Setting log level DEBUG for table1." << std::endl;
    setLoglevel(db, key2, "DEBUG");
    std::cout << "Setting log level SAI_LOG_LEVEL_ERROR for table1." << std::endl;
    setLoglevel(db, key3, "SAI_LOG_LEVEL_ERROR");

    sleep(1);

    char* argv[] = {"loglevel", "-d"};
    runLoglevel(argv);
    sleep(1);

    std::cout << "Checking log level for tables." << std::endl;
    checkLoglevel(db, key1, "NOTICE");
    checkLoglevel(db, key2, "NOTICE");
    checkLoglevel(db, key3, "SAI_LOG_LEVEL_NOTICE");

    std::cout << "Done." << std::endl;
}

// A component registered only in STATE_DB, with no CONFIG_DB row, is a valid
// target for -c and is listed by -p; -d resets configured rows only and
// creates none.
TEST(LOGLEVEL, RegisteredComponentWithoutConfigRow)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();

    DBConnector stateDb("STATE_DB", 0);
    swss::Table stateTable(&stateDb, STATE_LOGGER_TABLE_NAME);
    stateTable.set("registered1", { { DAEMON_LOGLEVEL, "NOTICE" }, { DAEMON_LOGOUTPUT, "SYSLOG" } });
    stateTable.set("registered2", { { DAEMON_LOGLEVEL, "NOTICE" }, { DAEMON_LOGOUTPUT, "SYSLOG" } });
    stateTable.set("SAI_API_registered3", { { DAEMON_LOGLEVEL, "SAI_LOG_LEVEL_NOTICE" }, { DAEMON_LOGOUTPUT, "SYSLOG" } });

    char* argvOne[] = {"loglevel", "-l", "INFO", "-c", "registered1"};
    runLoglevel(argvOne);
    checkLoglevel(db, "registered1", "INFO");
    EXPECT_FALSE(configRowExists(db, "registered2"));

    char* argvPrint[] = {"loglevel", "-p"};
    std::string printed = runLoglevel(argvPrint);
    EXPECT_NE(printed.find(line("registered1", "INFO")), std::string::npos) << printed;
    EXPECT_NE(printed.find(line("registered2", "NOTICE")), std::string::npos) << printed;
    EXPECT_NE(printed.find(line("SAI_API_registered3", "SAI_LOG_LEVEL_NOTICE")), std::string::npos) << printed;
    // registered1 has both a CONFIG_DB and a STATE_DB row and is listed once.
    const std::string listing = "\n" + printed;
    size_t first = listing.find("\nregistered1 ");
    ASSERT_NE(first, std::string::npos) << printed;
    EXPECT_EQ(listing.find("\nregistered1 ", first + 1), std::string::npos) << printed;

    char* argvDefault[] = {"loglevel", "-d"};
    runLoglevel(argvDefault);
    checkLoglevel(db, "registered1", "NOTICE");
    EXPECT_FALSE(configRowExists(db, "registered2"));
    EXPECT_FALSE(configRowExists(db, "SAI_API_registered3"));

    stateTable.del("registered1");
    stateTable.del("registered2");
    stateTable.del("SAI_API_registered3");
}

// -r deletes the whole configured row, which returns the component to its
// own default; -r -a removes every configured non-SAI row, -s -r -a the SAI ones.
TEST(LOGLEVEL, RemoveSetting)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();

    DBConnector stateDb("STATE_DB", 0);
    swss::Table stateTable(&stateDb, STATE_LOGGER_TABLE_NAME);
    stateTable.set("registered1", { { DAEMON_LOGLEVEL, "NOTICE" }, { DAEMON_LOGOUTPUT, "SYSLOG" } });

    swss::Table configTable(&db, CFG_LOGGER_TABLE_NAME);
    configTable.set("configured1", { { DAEMON_LOGLEVEL, "DEBUG" }, { DAEMON_LOGOUTPUT, "STDERR" } });
    configTable.set("configured2", { { DAEMON_LOGLEVEL, "INFO" } });
    configTable.set("SAI_API_configured3", { { DAEMON_LOGLEVEL, "SAI_LOG_LEVEL_DEBUG" } });

    // configured1 reloads its level only on SIGHUP, so -r says so.
    stateTable.set("configured1", { { DAEMON_LOGLEVEL, "DEBUG" }, { DAEMON_REQUIRE_MANUAL_REFRESH, "true" } });
    char* argvOne[] = {"loglevel", "-r", "-c", "configured1"};
    EXPECT_NE(runLoglevel(argvOne).find("configured1 applies the change once it receives SIGHUP"),
              std::string::npos);
    stateTable.del("configured1");
    EXPECT_FALSE(configRowExists(db, "configured1"));
    EXPECT_TRUE(configRowExists(db, "configured2"));

    // A component without a row has nothing to delete, but one that refreshes
    // only on SIGHUP may still hold the level of a row removed by other means.
    stateTable.hset("registered1", DAEMON_REQUIRE_MANUAL_REFRESH, "true");
    char* argvRegistered[] = {"loglevel", "-r", "-c", "registered1"};
    EXPECT_EQ(runLoglevel(argvRegistered), "registered1 applies the change once it receives SIGHUP\n");
    EXPECT_FALSE(configRowExists(db, "registered1"));

    char* argvSai[] = {"loglevel", "-s", "-r", "-c", "configured3"};
    runLoglevel(argvSai);
    EXPECT_FALSE(configRowExists(db, "SAI_API_configured3"));
    EXPECT_TRUE(configRowExists(db, "configured2"));

    // -r -a and -s -r -a each give the SIGHUP hint for every component of
    // their kind, with or without a row, as -r -c does.
    configTable.set("SAI_API_configured3", { { DAEMON_LOGLEVEL, "SAI_LOG_LEVEL_DEBUG" } });
    stateTable.set("configured2", { { DAEMON_LOGLEVEL, "INFO" }, { DAEMON_REQUIRE_MANUAL_REFRESH, "true" } });
    stateTable.set("SAI_API_configured3", { { DAEMON_LOGLEVEL, "SAI_LOG_LEVEL_DEBUG" }, { DAEMON_REQUIRE_MANUAL_REFRESH, "true" } });
    const std::string hint2 = "configured2 applies the change once it receives SIGHUP\n";
    const std::string hintRegistered = "registered1 applies the change once it receives SIGHUP\n";
    const std::string hint3 = "SAI_API_configured3 applies the change once it receives SIGHUP\n";
    char* argvAll[] = {"loglevel", "-r", "-a"};
    EXPECT_EQ(runLoglevel(argvAll), hint2 + hintRegistered);
    EXPECT_FALSE(configRowExists(db, "configured2"));
    EXPECT_TRUE(configRowExists(db, "SAI_API_configured3"));

    char* argvAllSai[] = {"loglevel", "-s", "-r", "-a"};
    EXPECT_EQ(runLoglevel(argvAllSai), hint3);
    EXPECT_FALSE(configRowExists(db, "SAI_API_configured3"));

    stateTable.del("configured2");
    stateTable.del("SAI_API_configured3");
    stateTable.del("registered1");
}

// -d and -r together are rejected and change nothing. swssloglevel exits, so
// it runs in a death-test child; the threadsafe style re-executes the test
// binary for that child.
TEST(LOGLEVEL, ResetAndRemoveRejected)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    setLoglevel(db, "configured1", "DEBUG");

    testing::FLAGS_gtest_death_test_style = "threadsafe";
    char* argvResetRemove[] = {"loglevel", "-d", "-r", "-a"};
    EXPECT_EXIT(swssloglevelToStderr(argvResetRemove), testing::ExitedWithCode(EXIT_FAILURE),
                "-d and -r cannot be used together");

    checkLoglevel(db, "configured1", "DEBUG");
}

// -r needs exactly one of -c and -a, and no -l, and -c must name a known
// component.
TEST(LOGLEVEL, RemoveRequiresOneTarget)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    setLoglevel(db, "configured1", "DEBUG");

    testing::FLAGS_gtest_death_test_style = "threadsafe";
    const char* oneTarget = "-r takes either -c or -a, and no -l";
    char* argvAlone[] = {"loglevel", "-r"};
    EXPECT_EXIT(swssloglevelToStderr(argvAlone), testing::ExitedWithCode(EXIT_FAILURE), oneTarget);
    char* argvBoth[] = {"loglevel", "-r", "-a", "-c", "configured1"};
    EXPECT_EXIT(swssloglevelToStderr(argvBoth), testing::ExitedWithCode(EXIT_FAILURE), oneTarget);
    char* argvLevel[] = {"loglevel", "-r", "-l", "DEBUG", "-c", "configured1"};
    EXPECT_EXIT(swssloglevelToStderr(argvLevel), testing::ExitedWithCode(EXIT_FAILURE), oneTarget);
    char* argvEmptyLevel[] = {"loglevel", "-r", "-l", "", "-c", "configured1"};
    EXPECT_EXIT(swssloglevelToStderr(argvEmptyLevel), testing::ExitedWithCode(EXIT_FAILURE), oneTarget);
    char* argvUnknown[] = {"loglevel", "-r", "-c", "no_such_component"};
    EXPECT_EXIT(swssloglevelToStderr(argvUnknown), testing::ExitedWithCode(EXIT_FAILURE),
                "Component not present in DB");

    EXPECT_TRUE(configRowExists(db, "configured1"));
}

// A SAI_API_ component named without -s takes no swss level, and the row is
// left as it was.
TEST(LOGLEVEL, SaiComponentRejectsSwssLevel)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    setLoglevel(db, "SAI_API_configured1", "SAI_LOG_LEVEL_NOTICE");

    testing::FLAGS_gtest_death_test_style = "threadsafe";
    char* argvSet[] = {"loglevel", "-l", "DEBUG", "-c", "SAI_API_configured1"};
    EXPECT_EXIT(swssloglevelToStderr(argvSet), testing::ExitedWithCode(EXIT_FAILURE),
                "needs -s and a SAI level");

    checkLoglevel(db, "SAI_API_configured1", "SAI_LOG_LEVEL_NOTICE");
}

// -l -c and -d say when a target applies the change only on SIGHUP, as -r does.
TEST(LOGLEVEL, SetReportsManualRefresh)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();

    DBConnector stateDb("STATE_DB", 0);
    swss::Table stateTable(&stateDb, STATE_LOGGER_TABLE_NAME);
    stateTable.set("refreshed1", { { DAEMON_LOGLEVEL, "NOTICE" }, { DAEMON_REQUIRE_MANUAL_REFRESH, "true" } });
    stateTable.set("plain1", { { DAEMON_LOGLEVEL, "NOTICE" } });
    const std::string hint = "refreshed1 applies the change once it receives SIGHUP";

    char* argvSet[] = {"loglevel", "-l", "DEBUG", "-c", "refreshed1"};
    EXPECT_NE(runLoglevel(argvSet).find(hint), std::string::npos);

    char* argvPlain[] = {"loglevel", "-l", "DEBUG", "-c", "plain1"};
    EXPECT_EQ(runLoglevel(argvPlain), "");

    char* argvDefault[] = {"loglevel", "-d"};
    std::string printed = runLoglevel(argvDefault);
    EXPECT_NE(printed.find(hint), std::string::npos) << printed;
    EXPECT_EQ(printed.find("plain1"), std::string::npos) << printed;

    stateTable.del("refreshed1");
    stateTable.del("plain1");
}

// -p lists a component that has only a CONFIG_DB LOGGER row, whatever wrote
// it, at its configured level.
TEST(LOGLEVEL, PrintConfiguredOnly)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    setLoglevel(db, "legacy1", "WARN");

    char* argvPrint[] = {"loglevel", "-p"};
    std::string printed = runLoglevel(argvPrint);
    EXPECT_NE(printed.find(line("legacy1", "WARN")), std::string::npos) << printed;
}

// -p reports a component whose level is in neither DB, here one whose
// CONFIG_DB row holds only an output, and fails.
TEST(LOGLEVEL, PrintUnknownLevel)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    swss::Table configTable(&db, CFG_LOGGER_TABLE_NAME);
    configTable.set("outputonly1", { { DAEMON_LOGOUTPUT, "SYSLOG" } });

    char* argvPrint[] = {"loglevel", "-p"};
    testing::internal::CaptureStderr();
    std::string out = runLoglevel(argvPrint, EXIT_FAILURE);
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_NE(err.find(line("outputonly1", "Unknown log level")), std::string::npos) << err;
    EXPECT_EQ(out.find("outputonly1"), std::string::npos) << out;
}

// A STATE_DB read that fails after the key listing is reported once, and -p
// goes on without STATE_DB: configured components are still printed, and
// components only STATE_DB listed are skipped rather than reported as errors.
TEST(LOGLEVEL, StateDbFailsMidCommand)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    setLoglevel(db, "configured1", "INFO");

    // A string where a hash is expected is listed by the key scan but fails
    // HGET with WRONGTYPE. It sorts first, so the later reads find no table.
    DBConnector stateDb("STATE_DB", 0);
    const std::string broken = std::string(STATE_LOGGER_TABLE_NAME) + "|broken1";
    stateDb.set(broken, "not-a-hash");
    swss::Table stateTable(&stateDb, STATE_LOGGER_TABLE_NAME);
    stateTable.set("registered1", { { DAEMON_LOGLEVEL, "NOTICE" } });

    char* argvPrint[] = {"loglevel", "-p"};
    testing::internal::CaptureStderr();
    std::string out = runLoglevel(argvPrint, EXIT_SUCCESS);
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_NE(out.find(line("configured1", "INFO")), std::string::npos) << out;
    EXPECT_EQ(out.find("registered1"), std::string::npos) << out;
    EXPECT_NE(err.find("STATE_DB unavailable, continuing without it"), std::string::npos) << err;
    EXPECT_EQ(err.find("Unknown log level"), std::string::npos) << err;

    stateDb.del(broken);
    stateTable.del("registered1");
}

// Child side of StateDbUnavailable: exits 0 when -p lists and -l -c sets the
// configured component.
[[ noreturn ]] static void runWithoutStateDb(const char* path)
{
    SonicDBConfig::reset();
    SonicDBConfig::initialize(path);

    char* argvPrint[] = {"loglevel", "-p"};
    optind = 0;
    testing::internal::CaptureStdout();
    int printed = swssloglevel(2, argvPrint);
    bool listed = testing::internal::GetCapturedStdout().find("configured1") != std::string::npos;

    if (printed != EXIT_SUCCESS || !listed)
    {
        _exit(1);
    }

    // -c returns, where -a exits, so the result can be checked here.
    char* argvSet[] = {"loglevel", "-l", "DEBUG", "-c", "configured1"};
    optind = 0;
    int set = swssloglevel(5, argvSet);
    DBConnector configDb("CONFIG_DB", 0);
    auto level = configDb.hget(std::string(CFG_LOGGER_TABLE_NAME) + "|configured1", DAEMON_LOGLEVEL);

    _exit(set == EXIT_SUCCESS && level && *level == "DEBUG" ? 0 : 2);
}

// Without STATE_DB, swssloglevel still lists and sets the configured
// components. Runs in a child, which points STATE_DB at a dead socket.
TEST(LOGLEVEL, StateDbUnavailable)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    setLoglevel(db, "configured1", "INFO");

    // Re-executed, as in ResetAndRemoveRejected.
    testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_EXIT(runWithoutStateDb(STATE_DB_DOWN_CONFIG), testing::ExitedWithCode(0), "STATE_DB unavailable");
}

// -l -a sets every non-SAI component, including one registered only in
// STATE_DB, and says when a target applies the change only on SIGHUP.
TEST(LOGLEVEL, SetAllIncludesRegistered)
{
    DBConnector db("CONFIG_DB", 0);
    clearConfigDB();
    setLoglevel(db, "configured1", "INFO");
    setLoglevel(db, "SAI_API_configured2", "SAI_LOG_LEVEL_INFO");

    DBConnector stateDb("STATE_DB", 0);
    swss::Table stateTable(&stateDb, STATE_LOGGER_TABLE_NAME);
    stateTable.set("registered1", { { DAEMON_LOGLEVEL, "NOTICE" }, { DAEMON_REQUIRE_MANUAL_REFRESH, "true" } });

    // Re-executed, as in ResetAndRemoveRejected.
    testing::FLAGS_gtest_death_test_style = "threadsafe";
    char* argvAll[] = {"loglevel", "-l", "DEBUG", "-a"};
    EXPECT_EXIT(swssloglevelToStderr(argvAll), testing::ExitedWithCode(EXIT_SUCCESS),
                "registered1 applies the change once it receives SIGHUP");

    checkLoglevel(db, "configured1", "DEBUG");
    checkLoglevel(db, "registered1", "DEBUG");
    checkLoglevel(db, "SAI_API_configured2", "SAI_LOG_LEVEL_INFO");

    stateTable.del("registered1");
}
