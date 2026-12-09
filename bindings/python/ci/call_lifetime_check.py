"""A Call stays safe to use after its call has ended, and after shutdown().

Run by .github/workflows/pypi.yml on each wheel's own platform, and by hand
from a source tree:

    PYTHONPATH=bindings/python MEDUT_LIB=$PWD/dist/linux/x86_64/medut.so \
        python3 bindings/python/ci/call_lifetime_check.py

The SDK frees a call once its terminal event has been delivered.  A Call that
kept only the handle reached into freed memory on its next hangup(): under
ASan (LD_PRELOAD the shared runtime, MEDUT_LIB an ASan build of medut.so) a
heap-use-after-free, without it usually nothing visible.

The calls go to two SIP peers of this script's own, on this host's first
non-loopback IPv4 (the stack will not take a loopback media address): one
answers every INVITE with 486 Busy Here, the other never answers.
"""

import gc
import socket
import sys
import threading

import medut as sdk

TERMINAL = ("ended", "cancelled", "failed")
KEEP = ("via", "v", "from", "f", "to", "t", "call-id", "i", "cseq")

failures = []


def check(label, good, detail=""):
    print(f"  {'ok  ' if good else 'FAIL'} {label}{': ' + detail if detail else ''}",
          flush=True)
    if not good:
        failures.append(label)


def outcome(fn):
    try:
        fn()
        return "returned"
    except Exception as e:  # noqa: BLE001
        return f"raised {type(e).__name__}: {e}"


def host_ipv4():
    # connect() on a UDP socket only picks a route: nothing is sent.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect(("10.255.255.255", 9))
        return s.getsockname()[0]


def busy_peer(sock):
    """Answer each INVITE with 486; ignore everything else (the ACK)."""
    while True:
        data, addr = sock.recvfrom(65535)
        msg = data.decode(errors="replace")
        if not msg.startswith("INVITE "):
            continue
        out = []
        for h in msg.split("\r\n\r\n", 1)[0].split("\r\n")[1:]:
            name = h.split(":", 1)[0].strip().lower()
            if name in KEEP:
                if name in ("to", "t") and ";tag=" not in h:
                    h += ";tag=busy"
                out.append(h)
        sock.sendto(("SIP/2.0 486 Busy Here\r\n" + "\r\n".join(out) +
                     "\r\nContent-Length: 0\r\n\r\n").encode(), addr)


def peer(host, serve):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((host, 0))
    if serve:
        threading.Thread(target=serve, args=(sock,), daemon=True).start()
    return sock, sock.getsockname()[1]


HOST = host_ipv4()
busy_sock, BUSY = peer(HOST, busy_peer)
silent_sock, SILENT = peer(HOST, None)

state_events = []          # (call, state) for every call_state event
ended = threading.Condition()


@sdk.on("call_state")
def _(ev):
    with ended:
        state_events.append((ev.call, ev.state))
        ended.notify_all()


def wait_for(pred, timeout=15):
    with ended:
        return ended.wait_for(pred, timeout)


def has_state(call, states):
    # By handle, not identity: one Call per call is checked on its own.
    return lambda: any(c is not None and c.handle == call.handle and
                       s in states for c, s in state_events)


def while_running(steps):
    """Run steps() on a worker thread while run() dispatches events here, on
    the thread that started the SDK, as an app does; run() shuts the SDK
    down once steps() is done."""
    error = []

    def worker():
        try:
            steps()
        except BaseException as e:  # noqa: BLE001
            error.append(e)
        finally:
            sdk.stop()

    threading.Thread(target=worker, daemon=True).start()
    sdk.run()
    if error:
        raise error[0]


def settle():
    """Let the event thread finish with the last events and the dispatcher
    drop them: with the old binding, this is when an ended call was freed."""
    wait_for(lambda: False, 0.5)
    gc.collect()


calls = {}  # the calls the steps share, by name


def ended_call():
    """1. A call that ended: every method, after its terminal event."""
    print("a call that ended", flush=True)
    call = calls["ended"] = acc.call(f"sip:bob@{HOST}:{BUSY}")
    if not wait_for(has_state(call, TERMINAL)):
        sys.exit(f"FAIL: the call never ended ({state_events})")
    settle()

    check("is_ended()", call.is_ended())
    check("one Call per call", all(c is call for c, _ in state_events),
          f"{len(state_events)} events")
    for name, fn in (("hangup", call.hangup), ("hangup again", call.hangup),
                     ("info", call.info), ("stats", call.stats),
                     ("record_stop", call.record_stop),
                     ("is_held", call.is_held), ("is_muted", call.is_muted)):
        o = outcome(fn)
        check(name, o == "returned", o)
    state = call.info()["state"]
    check("info() reads the ended call", state == "failed", state)
    for name, fn in (("answer", call.answer), ("hold", call.hold),
                     ("send_dtmf", lambda: call.send_dtmf("1")),
                     ("mute", call.mute),
                     ("transfer", lambda: call.transfer(f"sip:carol@{HOST}"))):
        o = outcome(fn)
        check(name, o.startswith("raised CallEndedError"), o)


def many_calls():
    """2. Each Call lets its terminal event go once it is collected."""
    print("ten more calls, dropped", flush=True)
    batch = [acc.call(f"sip:bob{i}@{HOST}:{BUSY}") for i in range(10)]
    check("all ended",
          wait_for(lambda: all(has_state(c, TERMINAL)() for c in batch)))
    finalizers = [c._terminal for c in batch if c._terminal is not None]
    check("each kept its terminal event", len(finalizers) == len(batch),
          f"{len(finalizers)} of {len(batch)}")
    keep = calls["ended"]
    with ended:
        state_events[:] = [(c, s) for c, s in state_events if c is keep]
    del batch
    settle()
    check("released once collected", not any(f.alive for f in finalizers),
          f"{sum(f.alive for f in finalizers)} still held")
    check("no live calls left", not sdk._live_calls,
          f"{len(sdk._live_calls)}")


def in_progress():
    """3. A call still being set up when the SDK shuts down."""
    print("a call in progress at shutdown", flush=True)
    calls["ringing"] = acc.call(f"sip:dave@{HOST}:{SILENT}")
    check("not ended before shutdown", not calls["ringing"].is_ended())


def after_shutdown():
    ringing = calls["ringing"]
    check("is_ended() after shutdown", ringing.is_ended())
    o = outcome(ringing.hangup)
    check("hangup after shutdown", o == "returned", o)
    check("is_held after shutdown", ringing.is_held() is False)
    for name in ("ringing", "ended"):
        o = outcome(calls[name].info)
        check(f"info on the {name} call after shutdown",
              o.startswith("raised RuntimeError") and "not running" in o, o)


def restarted():
    """4. Started again: new calls work, the old ones still refuse."""
    print("after a restart", flush=True)
    again = acc.call(f"sip:erin@{HOST}:{BUSY}")
    check("a new call ends normally", wait_for(has_state(again, TERMINAL)))
    check("its info() works", outcome(again.info) == "returned")
    o = outcome(calls["ended"].info)
    check("a call from before the restart still refuses", "not running" in o, o)


print(f"peers on {HOST}: busy :{BUSY}, silent :{SILENT}", flush=True)
acc = sdk.create_account(f"sip:alice@{HOST}:{BUSY}", "x", transport="udp")
while_running(lambda: (ended_call(), many_calls(), in_progress()))
after_shutdown()

acc = sdk.create_account(f"sip:alice@{HOST}:{BUSY}", "x", transport="udp")
while_running(restarted)

held = calls["ended"]._terminal
calls.clear()
with ended:
    state_events.clear()
gc.collect()
check("an ended call's event released after shutdown", not held.alive)

if failures:
    sys.exit(f"FAIL: {', '.join(failures)}")
print("PASS")
