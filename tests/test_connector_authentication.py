"""Incremental connector coverage using the isolated native-auth fixture."""

import json
import subprocess
import sys

import pytest
import redis
from swsscommon import swsscommon as swss
from test_redis_authentication import protected  # noqa: F401


def test_sonicv2_authentication_is_explicit(protected):
    legacy = swss.SonicV2Connector(use_unix_socket_path=True)
    legacy.connect("STATE_DB", retry_on=False)
    with pytest.raises(RuntimeError, match="NOPERM"):
        legacy.set("STATE_DB", "legacy", "field", "denied")
    writer = swss.SonicV2Connector(use_unix_socket_path=True, authenticate=True)
    writer.connect("STATE_DB", retry_on=False)
    writer.set("STATE_DB", "explicit", "field", "allowed")
    assert writer.get("STATE_DB", "explicit", "field") == "allowed"
    writer.close("STATE_DB")
    writer.connect("STATE_DB", retry_on=False)
    writer.set("STATE_DB", "reopened", "field", "allowed")


def test_sonicv2_keeps_transport_selection(protected):
    with pytest.raises(ValueError, match="explicit Unix socket"):
        swss.SonicV2Connector(authenticate=True)
    legacy = swss.SonicV2Connector()
    with pytest.raises(RuntimeError, match="Unable to connect to redis"):
        legacy.connect("STATE_DB", retry_on=False)


@pytest.mark.parametrize("authenticate", [False, True])
def test_dbinterface_explicit_connection(protected, authenticate):
    interface = swss.DBInterface()
    interface.set_redis_kwargs(protected["socket"], "", 0)
    if authenticate:
        interface.set_authentication(swss.SonicDBKey())
    interface.connect(6, "STATE_DB", False)
    if authenticate:
        interface.get_redis_client("STATE_DB").set("interface", "allowed")
    else:
        with pytest.raises(RuntimeError, match="NOPERM"):
            interface.get_redis_client("STATE_DB").set("interface", "denied")
    interface.close()


def test_dbinterface_requires_close_before_enabling_authentication(protected):
    interface = swss.DBInterface()
    interface.set_redis_kwargs(protected["socket"], "", 0)
    interface.connect(6, "STATE_DB", False)
    with pytest.raises(ValueError, match="Close existing connections"):
        interface.set_authentication(swss.SonicDBKey())
    interface.close()
    interface.set_authentication(swss.SonicDBKey())
    interface.connect(6, "STATE_DB", False)
    interface.get_redis_client("STATE_DB").set("upgraded", "allowed")


def test_sonicv2_recovery_keeps_authentication(protected):
    writer = swss.SonicV2Connector(use_unix_socket_path=True, authenticate=True)
    writer.connect("STATE_DB", retry_on=False)
    writer.set("STATE_DB", "recovery", "field", "before")
    protected["writer"].execute_command("CLIENT", "KILL", "USER", "test-writer", "SKIPME", "yes")
    assert writer.get("STATE_DB", "recovery", "field") == "before"
    writer.set("STATE_DB", "recovery", "field", "after")
    assert protected["writer"].hget("recovery", "field") == b"after"


def test_countertable_recovery_keeps_authentication_and_db(protected):
    metadata = protected["work"] / "counters_database_config.json"
    sock = protected["socket"]
    metadata.write_text(json.dumps({
        "INSTANCES": {"redis": {"hostname": "127.0.0.1", "port": 0, "unix_socket_path": sock}},
        "DATABASES": {name: {"id": dbid, "separator": sep, "instance": "redis"}
                      for name, dbid, sep in [("STATE_DB", 6, "|"), ("COUNTERS_DB", 2, ":"),
                                              ("GB_COUNTERS_DB", 10, ":")]},
    }))
    swss.SonicDBConfig.reset()
    swss.SonicDBConfig.initialize(str(metadata))

    oid, field = "oid:0x1000000000001", "SAI_PORT_STAT_IF_IN_ERRORS"
    admin = {db: redis.Redis(unix_socket_path=sock, db=db, username="test-writer",
                             password="test-only-password") for db in (0, 2)}
    admin[2].hset("COUNTERS_PORT_NAME_MAP", "Ethernet0", oid)
    admin[2].hset(f"COUNTERS:{oid}", field, "42")
    # Same key with another value in DB 0: a reconnect that loses SELECT reads "7" instead.
    admin[0].hset(f"COUNTERS:{oid}", field, "7")
    # Reads now need the authenticated user, so a reconnect that loses AUTH fails.
    admin[2].execute_command("ACL", "SETUSER", "default", "resetkeys")
    # Only the table's connections remain for the kill below.
    admin[0].connection_pool.disconnect()

    table = swss.CounterTable(swss.DBConnector("COUNTERS_DB", 500, False, "", True))
    port = swss.PortCounter(swss.PortCounter.Mode_ASIC)
    cache = swss.PortCounter.keyCacheInstance()
    cache.enable(table)
    try:
        assert list(table.hget(port, "Ethernet0", field)) == [True, "42"]
        # The table's COUNTERS_DB and GB_COUNTERS_DB connections must both be dropped.
        assert admin[2].execute_command("CLIENT", "KILL", "USER", "test-writer", "SKIPME", "yes") == 2
        assert list(table.hget(port, "Ethernet0", field)) == [True, "42"]
    finally:
        cache.disable()


@pytest.mark.parametrize("recover", [False, True])
def test_authenticated_connection_waits_for_redis(protected, recover):
    # A separate process restarts Redis while the native call is blocked.
    # Recovery leaves Redis down past the first reconnect attempt.
    program = """
import subprocess, sys
import redis
from swsscommon import swsscommon as s
s.SonicDBConfig.initialize(sys.argv[1])
c = s.SonicV2Connector(use_unix_socket_path=True, authenticate=True)
recover = sys.argv[3] == 'True'
if recover:
    c.connect('STATE_DB', retry_on=False)
    c.set('STATE_DB', 'retry', 'field', 'before')
admin = redis.Redis(unix_socket_path=sys.argv[2], username='test-writer', password='test-only-password')
admin.shutdown(nosave=True)
restart = subprocess.Popen(['timeout', '30s', sys.executable, '-c',
    'import os,sys,time; time.sleep(float(sys.argv[1])); os.execlp("redis-server", "redis-server", sys.argv[2])',
    '12' if recover else '1', sys.argv[4]], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
try:
    if not recover:
        c.connect('STATE_DB', retry_on=True)
    c.set('STATE_DB', 'retry', 'field', 'after')
    assert c.get('STATE_DB', 'retry', 'field') == 'after'
finally:
    restart.terminate()
    restart.wait(timeout=5)
"""
    subprocess.run([sys.executable, "-c", program, str(protected["metadata"]),
                    protected["socket"], str(recover), str(protected["work"] / "redis.conf")],
                   check=True, timeout=35)


@pytest.mark.parametrize("authenticate", [False, True])
def test_nonretryable_connection_errors_remain_fail_fast(protected, authenticate):
    if authenticate:
        protected["secret"].write_text("wrong-test-password")
    path = protected["socket"] if authenticate else str(protected["work"] / "missing.sock")
    program = """
import sys
from swsscommon import swsscommon as s
s.SonicDBConfig.initialize(sys.argv[1])
c = s.DBInterface()
c.set_redis_kwargs(sys.argv[2], '', 0)
authenticate = sys.argv[3] == 'True'
try:
    if authenticate:
        c.set_authentication(s.SonicDBKey())
    c.connect(6, 'STATE_DB')
except RuntimeError as error:
    expected = 'authentication' if authenticate else 'Unable to connect to redis'
    assert expected in str(error)
else:
    raise AssertionError('connection unexpectedly succeeded')
"""
    subprocess.run([sys.executable, "-c", program, str(protected["metadata"]), path, str(authenticate)],
                   check=True, timeout=3)
