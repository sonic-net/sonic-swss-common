#ifndef __LOGGER_UT_H__
#define __LOGGER_UT_H__

void setLoglevel(swss::DBConnector& db, const  std::string& key, const  std::string& loglevel);

void clearConfigDB();

void prioNotify(const  std::string &component, const  std::string &prioStr);

void checkLoglevel(swss::DBConnector& db, const std::string& key, const  std::string& loglevel);

bool configRowExists(swss::DBConnector& db, const std::string& key);

// CONFIG_DB on the test redis, STATE_DB on a socket nothing listens on.
extern const char* const STATE_DB_DOWN_CONFIG;


#endif /* __LOGGER_UT_H__ */
