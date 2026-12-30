import signal
import os
import pytest
import multiprocessing
import threading
import time
from swsscommon import swsscommon

def test_config_db_listen_while_signal_received():
    """ Test performs ConfigDBConnector.listen() while signal is received,
    checks that the listen() call is interrupted and the regular KeyboardInterrupt is raised.
    """
    c=swsscommon.ConfigDBConnector()
    c.subscribe('A', lambda a: None)
    c.connect(wait_for_init=False)
    event = multiprocessing.Event()

    def signal_handler(signum, frame):
        event.set()
        sys.exit(0)

    signal.signal(signal.SIGUSR1, signal_handler)

    def listen():
        c.listen()

    thr = multiprocessing.Process(target=listen)
    thr.start()

    time.sleep(5)
    os.kill(thr.pid, signal.SIGUSR1)

    thr.join()

    assert event.is_set()


INIT_INDICATOR = swsscommon.ConfigDBConnector.INIT_INDICATOR


@pytest.fixture
def uninitialized_config_db():
    """ Clears the init indicator so that connect() blocks, and restores SIGINT handling afterwards. """
    db = swsscommon.DBConnector("CONFIG_DB", 0)
    db.delete(INIT_INDICATOR)
    old_handler = signal.getsignal(signal.SIGINT)
    timers = []

    def after(delay_sec, func, *args):
        timers.append(threading.Timer(delay_sec, func, args))
        timers[-1].start()

    yield db, after

    for timer in timers:
        timer.cancel()
        timer.join()
    signal.signal(signal.SIGINT, old_handler)
    db.set(INIT_INDICATOR, "1")


def test_config_db_connect_sigint_raises_one_keyboard_interrupt(uninitialized_config_db):
    """ Ctrl+C while connect() waits raises a single KeyboardInterrupt. """
    # Given: the indicator stays unset and SIGINT arrives after 1 second. The
    # indicator is set after 10 seconds only so a lost SIGINT cannot hang CI.
    db, after = uninitialized_config_db
    after(1, os.kill, os.getpid(), signal.SIGINT)
    after(10, db.set, INIT_INDICATOR, "1")

    # When: connecting. The sleep gives a second interrupt time to show up.
    with pytest.raises(KeyboardInterrupt) as exc_info:
        swsscommon.ConfigDBConnector().connect()
        time.sleep(1)

    # Then: the wait was interrupted, by one exception that says what it was.
    assert db.get(INIT_INDICATOR) is None
    assert "CONFIG_DB_INITIALIZED" in str(exc_info.value)
    assert exc_info.value.__context__ is None


@pytest.mark.parametrize("handler", [signal.SIG_IGN, lambda signum, frame: None])
def test_config_db_connect_keeps_waiting_if_sigint_does_not_raise(uninitialized_config_db, handler):
    """ connect() keeps waiting when SIGINT is ignored or its handler returns. """
    # Given: a SIGINT handler that does not raise, SIGINT after 1 second and
    # the indicator set after 3 seconds.
    db, after = uninitialized_config_db
    signal.signal(signal.SIGINT, handler)
    after(1, os.kill, os.getpid(), signal.SIGINT)
    after(3, db.set, INIT_INDICATOR, "1")

    # When: connecting.
    swsscommon.ConfigDBConnector().connect()

    # Then: connect() only returned once the indicator was set, and left the
    # handler in place.
    assert db.get(INIT_INDICATOR) == "1"
    assert signal.getsignal(signal.SIGINT) == handler


def test_sigint_after_overlapping_config_db_connects(uninitialized_config_db):
    """ SIGINT handling still works after two threads waited at the same time. """
    # Given: two threads whose waits overlapped and completed normally.
    db, after = uninitialized_config_db
    threads = [threading.Thread(target=lambda: swsscommon.ConfigDBConnector().connect()) for _ in range(2)]
    for thread in threads:
        thread.start()
    after(1, db.set, INIT_INDICATOR, "1")
    for thread in threads:
        thread.join()

    # When: SIGINT arrives afterwards.
    # Then: it raises KeyboardInterrupt as usual.
    with pytest.raises(KeyboardInterrupt):
        os.kill(os.getpid(), signal.SIGINT)
        time.sleep(1)
