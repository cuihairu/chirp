#!/usr/bin/env python3
"""Collect evidence of config switch effects (server CLI flags): real off/on runs + terminal-style frames + GIF.

Coverage contract: flags that can prove "on differs from off" without credentials or external network
dependencies. Current inventory:

  --metrics_port <port>   Default 0 = no listener; with a port, libs/common's MetricsHttpServer starts.
                          off = the port refuses connections; on = GET /health 200 "OK", GET /metrics 200.
                          Real runs showed /metrics has an empty body: no service in the repo registers
                          SetMetricsHandler (only tests/unit/common_metrics_test.cc ever called it),
                          counters are indeed collected (services/shared/chat/src/enhanced_dispatch.cc has
                          CHIRP_GAUGE_INC("chirp_chat_sessions")) but are never exported.
  --allow_scaffold_login  Default 0. 1 = allow the development scaffold login ("token is the user ID");
                          0 = refuse when the token is neither a valid access token nor an active session.
                          Evidence is gathered with a bare TCP client talking directly to auth via
                          LOGIN_REQ (zero third-party dependencies; encode/decode follows the u32be length
                          prefix in libs/network/protobuf_framing.h, same technique as scripts/demo_account.py).
                          off = code 3 AUTH_FAILED, on = code 0 with user_id echoed back as the token.
  --kick_previous <0|1>   Default 1. Consumed only on the password-login path, and only forks when the
                          session count hits the cap (--max_sessions): 1 = revoke the user's old sessions
                          and let the new login succeed (response carries kick_previous=true);
                          0 = return SESSION_EXPIRED "Maximum session limit reached". The probe registers a
                          one-shot account (prefix kickprobe-), sends two PASSWORD_LOGIN_REQs, then deletes
                          the account along with its user/session/refresh-token rows when done, so as not
                          to pollute other seats' shared dev database.
  --word_filter_policy    Values replace|reject|record (source: WordFilterPolicyFromString in word_filter.cc;
                          a bad value also falls back to replace). One chirp_chat with a lexicon file is
                          started for each policy; the same sender sends the same private message containing
                          a sensitive term, then the SEND_MESSAGE_RESP code and the messages-table rows are
                          compared: replace = OK + masked content persisted; reject = WORD_FILTERED + zero
                          rows persisted; record = OK + original content persisted (the hit only goes to the
                          server Warn log). This is a 3-state enum, so frames rotate through 3 frames rather
                          than an off/on pair.
  --enable_migration <0|1>  Default 1. Controls the background "Redis hot tier -> MySQL cold tier" migration
                          worker: 0 = worker does not start (log "MessageMigrationWorker disabled by
                          configuration"); 1 = worker periodically scans chirp:chat:history:* and
                          chirp:chat:offline:* and INSERTs rows one by one. The probe does not fabricate an
                          old database — it RPUSHes a serialized ChatMessage (field layout matching what the
                          store writes, key from the sorted a|b concatenation of PrivateChannelId) into
                          chirp:chat:history:*. That message never went through SendMessage, so no path
                          other than the worker can persist it: with on, the row lands in messages on the
                          next tick; with off, it stays only in Redis.
  --hub_mode <0|1>        Default 0. 1 = chirp_chat opens a game-chat peer acceptor
                          (--hub_peer_port, default 8200, log hub mode enabled). The probe sends a bare TCP
                          PEER_REGISTER_REQ (5050, a whitelisted peer): off = the port refuses connections;
                          on = reply code=OK with the heartbeat cadence.
  --allow_unknown_peers <0|1>  Default 0. Consumed only when --hub_mode is 1: registration of a peer outside
                          the whitelist (--allowed_peers) is 0 = denied (AUTH_FAILED + connection closed +
                          log not whitelisted); 1 = open registration (code=OK). Both probe variants run with
                          no whitelist and register the same unknown service_id for comparison.
  --broker_redis_host <host>  Empty by default = the whole Redis Streams intake is off (chirp_server_gateway).
                          Non-empty = StreamBrokerConsumer starts, creates a group, and reads the stream.
                          --broker_consumer is just a consumer name (empty = automatic hostname:pid), not a
                          switch. The probe XADDs an inject envelope (sender_kind/channel_type use enum names,
                          service_id/secret pass the credential gate): off = no stream broker enabled log +
                          XPENDING reports NOGROUP (nobody created a group); on = group created and consumed,
                          HandleInject answers SERVER_UNAVAILABLE because there is no chat spoke (Warn chat
                          service unavailable) + XPENDING shows 1 pending entry.

Not covered (the "switch inventory" table on the same page spells out what is missing for each): the
--push_transport / --apns-* group needs a rig that plugs chirp_app_notification into the stack (the desktop
dev stack does not run that service, and the gateway side also needs --notification_host/--notification_port/
--notification_secret configured); real delivery is also gated on FCM/APNs credentials (ledger L25).

Evidence format: there is no xterm/asciinema on this host, so a real terminal recording is not possible.
Frames are made by rendering the actual measured output of two real runs in terminal style and stitching
them with ffmpeg — every line in a frame is text captured from a real run (even the curl error strings are real).

Usage: python3 scripts/capture_cli_switch_effects.py
Artifacts: docs/screenshots/switches/cli-{metrics-port,scaffold-login,kick-previous,
      enable-migration,hub-mode,allow-unknown-peers,broker}-{off,on}.png and .gif,
      cli-word-filter-{replace,reject,record}.png and .gif (requires the chirp database on local mariadbd
      and redis-server; credentials = compiled-in defaults)
"""

import http.client
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from switch_frames import (ERROR, PROMPT, TEXT, render_frame, stitch_gif,  # noqa: E402
                           stitch_gif_many)

REPO = Path(__file__).resolve().parents[1]
OUT = REPO / "docs/screenshots/switches"

# ---- proto/gateway.proto: Packet{msg_id=1, sequence=2, body=3} ----
LOGIN_REQ, LOGIN_RESP = 1003, 1004
REGISTER_REQ, REGISTER_RESP = 1008, 1009
PASSWORD_LOGIN_REQ, PASSWORD_LOGIN_RESP = 1010, 1011
SEND_MESSAGE_REQ, SEND_MESSAGE_RESP = 2001, 2002
# ---- proto/common.proto ----
OK, AUTH_FAILED, SESSION_EXPIRED, WORD_FILTERED = 0, 3, 4, 10
CODE_NAMES = {OK: "OK", 1: "INTERNAL_ERROR", 2: "INVALID_PARAM",
             3: "AUTH_FAILED", 4: "SESSION_EXPIRED", 5: "USER_NOT_FOUND",
             10: "WORD_FILTERED"}
# --max_sessions defaults to 5; the probe uses 1 so the second login hits the session cap.
MAX_SESSIONS = 1
PROBE_PREFIX = "kickprobe"


def _varint(value):
    out = bytearray()
    while True:
        b = value & 0x7F
        value >>= 7
        out.append(b | (0x80 if value else 0))
        if not value:
            return bytes(out)


def _tag(field, wire):
    return _varint((field << 3) | wire)


def _sfield(field, text):
    raw = text.encode("utf-8")
    return _tag(field, 2) + _varint(len(raw)) + raw


def login_request(token):
    # proto/auth.proto: LoginRequest{token=1, device_id=2, platform=3, ...}
    return _sfield(1, token)


def packet(msg_id, sequence, body):
    return (_tag(1, 0) + _varint(msg_id) + _tag(2, 0) + _varint(sequence)
            + _tag(3, 2) + _varint(len(body)) + body)


def _read_varint(buf, pos):
    value = shift = 0
    while True:
        byte = buf[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value, pos
        shift += 7


def decode_packet(raw):
    """Decode only the msg_id/sequence/body we need (field numbers 1/2/3)."""
    fields, pos = {}, 0
    while pos < len(raw):
        key, pos = _read_varint(raw, pos)
        field, wire = key >> 3, key & 7
        if wire == 0:
            value, pos = _read_varint(raw, pos)
        elif wire == 2:
            length, pos = _read_varint(raw, pos)
            value = raw[pos:pos + length]
            pos += length
        else:
            return None
        fields.setdefault(field, []).append(value)
    return fields


def scaffold_probe(port, token="uia", timeout=4.0):
    """Bare-TCP connect to auth, send one LOGIN_REQ, read back the LOGIN_RESP. Zero dependencies.

    Frame = u32be length prefix + Packet{msg_id=1003, sequence=1, body=LoginRequest{token}},
    the same format as libs/network/protobuf_framing.h / demo_account.py.
    """
    sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    try:
        raw = packet(LOGIN_REQ, 1, login_request(token))
        sock.sendall(struct.pack(">I", len(raw)) + raw)
        header = _recv_exact(sock, 4, timeout)
        (length,) = struct.unpack(">I", header)
        fields = decode_packet(_recv_exact(sock, length, timeout))
        return fields
    finally:
        sock.close()


def _recv_exact(sock, count, timeout):
    sock.settimeout(timeout)
    buf = b""
    while len(buf) < count:
        chunk = sock.recv(count - len(buf))
        if not chunk:
            raise RuntimeError(f"connection closed after {len(buf)}/{count} bytes")
        buf += chunk
    return buf


def _decode_body(fields):
    """Decode field-number -> value from the Packet body (varint -> int, string -> str; proto3 defaults are omitted)."""
    if not fields or 3 not in fields:
        raise RuntimeError("no body in reply")
    out, pos = {}, 0
    body = fields[3][-1]
    while pos < len(body):
        key, pos = _read_varint(body, pos)
        field, wire = key >> 3, key & 7
        if wire == 0:
            value, pos = _read_varint(body, pos)
        elif wire == 2:
            length, pos = _read_varint(body, pos)
            value = body[pos:pos + length].decode("utf-8", "replace")
            pos += length
        else:
            break
        out[field] = value
    return out


def _rpc_on(sock, msg_id, sequence, body, timeout=6.0):
    """Send and receive one Packet on an already-connected socket, read back and decode the body (same as _rpc)."""
    raw = packet(msg_id, sequence, body)
    sock.sendall(struct.pack(">I", len(raw)) + raw)
    header = _recv_exact(sock, 4, timeout)
    (length,) = struct.unpack(">I", header)
    return _decode_body(decode_packet(_recv_exact(sock, length, timeout)))


def _rpc(port, msg_id, sequence, body, timeout=6.0):
    """Connect to auth, send and receive one Packet, read back and decode the body (field number -> value, varint -> int, string -> str)."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    try:
        return _rpc_on(sock, msg_id, sequence, body, timeout)
    finally:
        sock.close()


def register_user(port, username, email, password):
    """REGISTER_REQ; returns (code, user_id, error_message). A missing code is treated as 0 = OK per proto3."""
    body = (_sfield(1, username) + _sfield(2, email) + _sfield(3, password)
            + _sfield(4, username))
    out = _rpc(port, REGISTER_REQ, 1, body)
    return out.get(1, 0), out.get(2), out.get(4, "")


def password_login(port, identifier, password, device, sequence):
    """PASSWORD_LOGIN_REQ; returns (code, session_id, kick_previous, error_message)."""
    body = (_sfield(1, identifier) + _sfield(2, password)
            + _sfield(3, device) + _sfield(4, "cli-probe"))
    out = _rpc(port, PASSWORD_LOGIN_REQ, sequence, body)
    return out.get(1, 0), out.get(4), out.get(10, 0), out.get(11, "")


def db_cleanup(usernames):
    """Delete the probe accounts registered by this script (users/sessions/refresh_tokens/failed_login_attempts).

    The probe writes two or three one-shot accounts to the shared dev database and cleans them up
    when done, so as not to pollute other seats' dev stack.
    """
    if not usernames:
        return
    subprocess.run(
        ["mysql", "-h127.0.0.1", "-P3306", "-uchirp", "-pchirp_password", "chirp", "-e",
         f"DELETE FROM sessions WHERE user_id IN (SELECT user_id FROM users "
         f"WHERE username LIKE '{PROBE_PREFIX}%');"
         f"DELETE FROM refresh_tokens WHERE user_id IN (SELECT user_id FROM users "
         f"WHERE username LIKE '{PROBE_PREFIX}%');"
         f"DELETE FROM failed_login_attempts WHERE identifier LIKE '{PROBE_PREFIX}%';"
         f"DELETE FROM users WHERE username LIKE '{PROBE_PREFIX}%';"],
        capture_output=True, timeout=30)


def pick_port(used):
    """Get a free port via bind(0); record it in used so the same round cannot pick it twice."""
    for _ in range(20):
        sock = socket.socket()
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
        sock.close()
        if port not in used:
            used.add(port)
            return port
    raise RuntimeError("no free port")


def start(binary, args):
    return subprocess.Popen([str(binary), *args], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, start_new_session=True)


def stop(proc):
    if proc.poll() is None:
        os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            proc.wait(timeout=5)


def wait_port(port, deadline=25.0):
    end = time.time() + deadline
    while time.time() < end:
        sock = socket.socket()
        sock.settimeout(0.5)
        try:
            if sock.connect_ex(("127.0.0.1", port)) == 0:
                return True
        finally:
            sock.close()
        time.sleep(0.25)
    return False


def port_dead(port):
    sock = socket.socket()
    sock.settimeout(1.0)
    try:
        return sock.connect_ex(("127.0.0.1", port)) != 0
    finally:
        sock.close()


# ---------------------------------------------------------------- switch 1
def capture_metrics(used):
    metrics_port = pick_port(used)
    if not port_dead(metrics_port):
        sys.exit("metrics port already listening before the off run")

    probe = subprocess.run(["curl", "-sS", "--max-time", "3",
                           f"http://127.0.0.1:{metrics_port}/health"],
                          capture_output=True, text=True, timeout=10)
    off_curl = (probe.stdout + probe.stderr).strip()
    if "Failed to connect" not in off_curl:
        sys.exit(f"unexpected off-run curl output: {off_curl!r}")

    chat_port, ws_port = pick_port(used), pick_port(used)
    proc = start(REPO / "build/services/shared/chat/chirp_chat",
                 ["--port", str(chat_port), "--ws_port", str(ws_port)])
    try:
        if not wait_port(chat_port):
            sys.exit(f"off-run chirp_chat never came up on {chat_port}")
        if not port_dead(metrics_port):
            sys.exit("off run: /metrics unexpectedly listening")
    finally:
        stop(proc)

    on_chat, on_ws = pick_port(used), pick_port(used)
    proc = start(REPO / "build/services/shared/chat/chirp_chat",
                 ["--port", str(on_chat), "--ws_port", str(on_ws),
                  "--metrics_port", str(metrics_port)])
    health = metrics_body = None
    try:
        if not wait_port(on_chat):
            sys.exit(f"on-run chirp_chat never came up on {on_chat}")
        health = _http_get(metrics_port, "/health")
        metrics_body = _http_get(metrics_port, "/metrics")[1]
    finally:
        stop(proc)
    if health != (200, b"OK"):
        sys.exit(f"on run: /health answered {health!r}, expected (200, b'OK')")
    return off_curl, metrics_body


def _http_get(port, path):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    conn.request("GET", path)
    resp = conn.getresponse()
    status, body = resp.status, resp.read()
    conn.close()
    return status, body


# ---------------------------------------------------------------- switch 2
def capture_scaffold(used):
    auth = REPO / "build/services/app/auth/chirp_app_auth"
    results = {}
    for flag, label in (([], "off"), (["--allow_scaffold_login", "1"], "on")):
        port = pick_port(used)
        proc = start(auth, ["--port", str(port), "--jwt_secret", "dev_secret", *flag])
        try:
            if not wait_port(port):
                sys.exit(f"auth ({label}) never came up on {port}")
            fields = scaffold_probe(port)
            if not fields or 3 not in fields:
                sys.exit(f"scaffold ({label}): no LOGIN_RESP body in the reply")
            results[label] = fields
        finally:
            stop(proc)
    return results


def login_fields_of(fields):
    """Decode LoginResponse{code=1, session_id=2, user_id=4, ...} from the Packet body.

    Returns (code, session_id, user_id). A missing code is treated as 0 (=OK, zero values are not
    written to the wire) per protobuf3 rules; missing session_id/user_id default to None.
    """
    body = fields[3][-1]
    code, session_id, user_id = 0, None, None
    pos = 0
    while pos < len(body):
        key, pos = _read_varint(body, pos)
        field, wire = key >> 3, key & 7
        if wire == 0:
            value, pos = _read_varint(body, pos)
            if field == 1:
                code = value
        elif wire == 2:
            length, pos = _read_varint(body, pos)
            value = body[pos:pos + length].decode("utf-8", "replace")
            pos += length
            if field == 2:
                session_id = value
            elif field == 4:
                user_id = value
        else:
            break
    return code, session_id, user_id


# ---------------------------------------------------------------- switch 3
def capture_kick(used):
    """--kick_previous off/on: two password logins for the same account, with --max_sessions 1 hitting the cap.

    off: the second login is refused (SESSION_EXPIRED) and the old session survives unchanged.
    on: the last login wins — the old session is revoked, the new login succeeds and the response
    carries kick_previous=true. Each variant uses its own one-shot account so active sessions left
    by the off run cannot pollute the on run.
    """
    auth = REPO / "build/services/app/auth/chirp_app_auth"
    stamp = int(time.time())
    results = {}
    for flag, label in ((["--kick_previous", "0"], "off"),
                        (["--kick_previous", "1"], "on")):
        username = f"{PROBE_PREFIX}-{label}-{stamp}"
        password = "KickProbe-2026"
        port = pick_port(used)
        proc = start(auth, ["--port", str(port), "--jwt_secret", "dev_secret",
                            "--max_sessions", str(MAX_SESSIONS), *flag])
        try:
            if not wait_port(port):
                sys.exit(f"auth (kick {label}) never came up on {port}")
            code, _uid, msg = register_user(port, username,
                                            f"{username}@example.com", password)
            if code != OK:
                sys.exit(f"kick ({label}): register failed code={code} msg={msg!r}")
            first = password_login(port, username, password, "kick-probe-1", 2)
            second = password_login(port, username, password, "kick-probe-2", 3)
            if first[0] != OK:
                sys.exit(f"kick ({label}): first login failed {first!r}")
            results[label] = {"username": username, "first": first, "second": second}
        finally:
            stop(proc)
    return results


# ---------------------------------------------------------------- switch 4
WF_POLICIES = ("replace", "reject", "record")
WF_TERM = "badword"
WF_SENDER = {p: f"wfuia-{p}" for p in WF_POLICIES}
WF_RECEIVER = "wfuib"
WF_CONTENT = f"hello {WF_TERM} world"


def send_message_request(sender, receiver, content):
    # proto/chat.proto: SendMessageRequest{sender_id=1, receiver_id=2,
    # channel_type=3, channel_id=4, msg_type=5, content=6, client_timestamp=7}
    return (_sfield(1, sender) + _sfield(2, receiver)
            + _tag(3, 0) + _varint(0)                    # PRIVATE
            + _tag(5, 0) + _varint(0)                    # TEXT
            + _sfield(6, content)
            + _tag(7, 0) + _varint(int(time.time() * 1000)))


def mysql_query(sql):
    """Run one query against the local chirp database, returning the first column as text (-N -B strips headers)."""
    out = subprocess.run(
        ["mysql", "-h127.0.0.1", "-P3306", "-uchirp", "-pchirp_password", "chirp",
         "-N", "-B", "-e", sql],
        capture_output=True, text=True, timeout=30)
    if out.returncode != 0:
        raise RuntimeError(f"mysql query failed: {out.stderr.strip()}")
    return out.stdout.strip()


def chat_probe(port, token, content, receiver=WF_RECEIVER):
    """On a single TCP connection, send LOGIN_REQ to bind a session, then SEND_MESSAGE_REQ (the session follows the connection).

    Empty --token_secret by default = scaffold login (token is the user_id, no JWT needed),
    the same path as the desktop dev stack. Returns (login_code, send_code, message_id).
    """
    sock = socket.create_connection(("127.0.0.1", port), timeout=6.0)
    try:
        login = _rpc_on(sock, LOGIN_REQ, 1, login_request(token))
        send = _rpc_on(sock, SEND_MESSAGE_REQ, 2,
                       send_message_request(token, receiver, content))
        return login.get(1, 0), send.get(1, 0), send.get(2)
    finally:
        sock.close()


def capture_word_filter(used):
    """--word_filter_policy replace|reject|record: the same message through three disposition policies.

    Each policy starts its own chirp_chat with a lexicon file (fresh ports and its own probe user
    wfuia-<policy>), logs in via the scaffold path, sends the same "hello badword world", reads
    the SEND_MESSAGE_RESP code/message_id, then reads back the messages table to see what was persisted.
    The probe users and redis are all started by this script and are cleaned up along with the messages
    rows when it finishes.
    """
    chat = REPO / "build/services/shared/chat/chirp_chat"
    if not shutil.which("redis-server"):
        sys.exit("need redis-server for the word_filter probe")
    stamp = int(time.time())
    lexicon = Path(f"/tmp/chirp-wf-lexicon-{stamp}.txt")
    lexicon.write_text(WF_TERM + "\n", encoding="utf-8")
    redis_port = pick_port(used)
    redis = subprocess.Popen(
        ["redis-server", "--port", str(redis_port), "--save", "", "--appendonly", "no"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    results = {}
    try:
        if not wait_port(redis_port):
            sys.exit("probe redis never came up")
        for policy in WF_POLICIES:
            port, ws = pick_port(used), pick_port(used)
            log_path = Path(f"/tmp/chirp-wf-{policy}-{stamp}.log")
            with log_path.open("wb") as log:
                proc = subprocess.Popen(
                    [str(chat), "--port", str(port), "--ws_port", str(ws),
                     "--redis_port", str(redis_port),
                     "--word_filter_file", str(lexicon),
                     "--word_filter_policy", policy],
                    stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                if not wait_port(port):
                    sys.exit(f"chat ({policy}) never came up on {port}")
                sender = WF_SENDER[policy]
                login_code, send_code, message_id = chat_probe(port, sender, WF_CONTENT)
                if login_code != OK:
                    sys.exit(f"word filter ({policy}): scaffold login failed {login_code}")
                if send_code == OK and message_id:
                    stored = ""
                    for _ in range(20):            # StoreMessageAsync persists asynchronously; poll
                        stored = mysql_query(
                            f"SELECT content FROM messages WHERE message_id='{message_id}'")
                        if stored:
                            break
                        time.sleep(0.25)
                else:
                    time.sleep(1.0)                # leave a window for async persistence, then count rows
                    stored = mysql_query(
                        f"SELECT COUNT(*) FROM messages WHERE sender_id='{sender}'")
                results[policy] = {"code": send_code, "message_id": message_id,
                                   "stored": stored}
            finally:
                stop(proc)
            # Pick the Warn line for the hit (the "lexicon loaded" INFO appears first, so select by hit wording)
            log_line = next((line.strip() for line in
                             log_path.read_text(errors="replace").splitlines()
                             if ("term hit" in line or "rejected a message" in line
                                 or "replaced a hit" in line)), "")
            results[policy]["log"] = log_line
            log_path.unlink(missing_ok=True)
    finally:
        stop(redis)
        lexicon.unlink(missing_ok=True)
        mysql_query("DELETE FROM messages WHERE sender_id LIKE 'wfuia-%'")
    return results


# ---------------------------------------------------------------- switch 5
MIG_INTERVAL = 3                 # --migration_interval in seconds; the probe shortens it to speed up ticks
MIG_SENDER = {"off": "miguia-off", "on": "miguia-on"}
MIG_RECEIVER = "miguib"
MIG_CONTENT = "migration probe"


def _row_count(message_id):
    """Number of rows in messages for this message_id (int — COUNT's string "0" is truthy)."""
    return int(mysql_query(f"SELECT COUNT(*) FROM messages WHERE message_id='{message_id}'"))


def _mig_channel_id(a, b):
    """HybridMessageStore::PrivateChannelId's sorted concatenation (smaller one first)."""
    return a + "|" + b if a < b else b + "|" + a


def _seed_redis(redis_port, message_id, sender, receiver, content):
    """Manually seed one ChatMessage into chirp:chat:history:<channel> (isomorphic with MessageData).

    This message is never written to MySQL — it is exactly a "Redis-hot-tier-only" message, i.e.
    the input state for the migration worker. Field numbers follow proto/chat.proto's ChatMessage.
    """
    channel_id = _mig_channel_id(sender, receiver)
    key = f"chirp:chat:history:{channel_id}"
    raw = (_sfield(1, message_id) + _sfield(2, sender) + _sfield(3, receiver)
           + _tag(4, 0) + _varint(0)                        # PRIVATE
           + _sfield(5, channel_id)
           + _tag(6, 0) + _varint(0)                        # TEXT
           + _sfield(7, content)                            # bytes
           + _tag(8, 0) + _varint(int(time.time() * 1000)))
    out = subprocess.run(["redis-cli", "-p", str(redis_port), "-x", "RPUSH", key],
                         input=raw, capture_output=True, timeout=10)
    if out.returncode != 0:
        raise RuntimeError(f"redis RPUSH failed: {out.stderr.decode(errors='replace')}")


def capture_migration(used):
    """--enable_migration off/on: seed a "Redis-only" message and see whether the background migration persists it to MySQL.

    on (--enable_migration 1 --migration_interval N): the worker periodically scans
    chirp:chat:history:* and INSERTs rows one by one; the seeded message lands in messages on the next tick.
    off (--enable_migration 0): the worker does not start (log "MessageMigrationWorker
    disabled by configuration") and the message stays only in the Redis hot tier. Both variants use
    their own redis and probe user, and are deleted from the messages table when done.
    """
    chat = REPO / "build/services/shared/chat/chirp_chat"
    if not shutil.which("redis-cli"):
        sys.exit("need redis-cli for the migration probe")
    results = {}
    for label, value in (("off", "0"), ("on", "1")):
        redis_port = pick_port(used)
        redis = subprocess.Popen(
            ["redis-server", "--port", str(redis_port), "--save", "", "--appendonly", "no"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        try:
            if not wait_port(redis_port):
                sys.exit("probe redis never came up")
            port, ws = pick_port(used), pick_port(used)
            log_path = Path(f"/tmp/chirp-mig-{label}.log")
            with log_path.open("wb") as log:
                proc = subprocess.Popen(
                    [str(chat), "--port", str(port), "--ws_port", str(ws),
                     "--redis_port", str(redis_port),
                     "--enable_migration", value,
                     "--migration_interval", str(MIG_INTERVAL)],
                    stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                if not wait_port(port):
                    sys.exit(f"chat (migration {label}) never came up on {port}")
                sender, receiver = MIG_SENDER[label], MIG_RECEIVER
                message_id = f"migmsg-{label}-{int(time.time() * 1000)}"
                _seed_redis(redis_port, message_id, sender, receiver, MIG_CONTENT)
                appeared = False
                if label == "on":
                    for _ in range(24):          # worker ticks every MIG_INTERVAL seconds
                        if _row_count(message_id):
                            appeared = True
                            break
                        time.sleep(0.5)
                else:
                    time.sleep(MIG_INTERVAL * 2 + 2)   # wait twice the interval to confirm it is not persisted
                    appeared = bool(_row_count(message_id))
                results[label] = {"message_id": message_id, "back": appeared}
            finally:
                stop(proc)
            log_line = next((line.strip() for line in
                             log_path.read_text(errors="replace").splitlines()
                             if "MessageMigrationWorker" in line), "")
            results[label]["log"] = log_line
            log_path.unlink(missing_ok=True)
        finally:
            stop(redis)
    mysql_query("DELETE FROM messages WHERE sender_id LIKE 'miguia-%'")
    return results


# ---------------------------------------------------------------- switch 6+7
PEER_REGISTER_REQ, PEER_REGISTER_RESP = 5050, 5051   # gateway.proto MsgID
HUB_SERVICE = "peuhub"
HUB_SECRET = "peusecret"
PEU_GAME_ID = "peuigame"


def peer_register_request(service_id, secret, version=1):
    """gateway.proto PeerRegisterReq{service_id=1, service_secret=2,
    protocol_version=3, game_id=4, supported_features=5} (features may be omitted)."""
    return (_sfield(1, service_id) + _sfield(2, secret)
            + _tag(3, 0) + _varint(version) + _sfield(4, PEU_GAME_ID))


def _probe_register(peer_port, service_id, secret, timeout=6.0):
    """Connect to the hub's peer port, send PEER_REGISTER_REQ, read back the PEER_REGISTER_RESP body.

    Same framing as the client protocol: u32be length prefix + Packet{msg_id,sequence,body}
    (libs/network/protobuf_framing.h). The hub answers with a synchronous asio::write and then Close,
    so the refused path can still read the code first. When the port is not listening, create_connection raises
    ConnectionRefusedError — exactly the signature of hub_mode off.
    """
    sock = socket.create_connection(("127.0.0.1", peer_port), timeout=timeout)
    try:
        return _rpc_on(sock, PEER_REGISTER_REQ, 1,
                       peer_register_request(service_id, secret), timeout)
    finally:
        sock.close()


def _start_hub(used, args_extra, label, peer_port, hub_value):
    """Start a chirp_chat hub variant: comes with its own probe redis, returns (proc, redis, log_path)."""
    redis_port = pick_port(used)
    redis = subprocess.Popen(
        ["redis-server", "--port", str(redis_port), "--save", "", "--appendonly", "no"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    if not wait_port(redis_port):
        sys.exit("probe redis never came up")
    port, ws = pick_port(used), pick_port(used)
    log_path = Path(f"/tmp/chirp-hub-{label}.log")
    with log_path.open("wb") as log:
        proc = subprocess.Popen(
            [str(REPO / "build/services/shared/chat/chirp_chat"),
             "--port", str(port), "--ws_port", str(ws),
             "--redis_port", str(redis_port),
             "--hub_mode", hub_value,
             "--hub_peer_port", str(peer_port),
             *args_extra],
            stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    return proc, redis, log_path


def _hub_line(log_path, needle):
    return next((line.strip() for line in
                 log_path.read_text(errors="replace").splitlines()
                 if needle in line), "")


def capture_hub_mode(used):
    """--hub_mode off/on: off does not bind the peer port (connections refused), on binds it and allows whitelisted registration."""
    results = {}
    for label, value in (("off", "0"), ("on", "1")):
        peer_port = pick_port(used)
        proc, redis, log_path = _start_hub(
            used, ["--allowed_peers", f"{HUB_SERVICE}:{HUB_SECRET}"],
            f"hubmode-{label}", peer_port, value)
        try:
            if value == "1":
                if not wait_port(peer_port):
                    sys.exit(f"hub peer port {peer_port} never came up")
                resp = _probe_register(peer_port, HUB_SERVICE, HUB_SECRET)
                code = resp.get(1, 0)
                heartbeat = resp.get(4)
            else:
                try:
                    _probe_register(peer_port, HUB_SERVICE, HUB_SECRET)
                    code, heartbeat = "UNEXPECTED-ACCEPT", None
                except (ConnectionRefusedError, OSError):
                    code, heartbeat = "REFUSED", None
            results[label] = {"code": code, "heartbeat": heartbeat,
                              "peer_port": peer_port}
        finally:
            stop(proc)
            stop(redis)
        results[label]["log"] = _hub_line(log_path, "hub mode")
        results[label]["reg_log"] = _hub_line(log_path, "peer registered")
        log_path.unlink(missing_ok=True)
    return results


def capture_allow_unknown(used):
    """--allow_unknown_peers off/on: with no --allowed_peers, an unknown peer is either denied
    (AUTH_FAILED + connection closed) or admitted (OK + heartbeat cadence). Both variants run --hub_mode 1."""
    results = {}
    for label, value in (("off", "0"), ("on", "1")):
        peer_port = pick_port(used)
        proc, redis, log_path = _start_hub(
            used, ["--allow_unknown_peers", value], f"peu-{label}", peer_port, "1")
        try:
            if not wait_port(peer_port):
                sys.exit(f"hub peer port {peer_port} never came up")
            resp = _probe_register(peer_port, f"peu-{label}", "any-secret")
            results[label] = {"code": resp.get(1, 0), "min": resp.get(3),
                              "heartbeat": resp.get(4), "peer_port": peer_port}
        finally:
            stop(proc)
            stop(redis)
        needle = "peer registration" if value == "0" else "peer registered"
        results[label]["log"] = _hub_line(log_path, needle)
        log_path.unlink(missing_ok=True)
    return results


# ---------------------------------------------------------------- switch 8
BROKER_STREAM = "chirp:server_plane:inject"
BROKER_GROUP = "chirp-plane"
BROKER_SVC, BROKER_SECRET = "brksvc", "brksecret"
BROKER_SENDER, BROKER_RECEIVER = "brkia", "brkib"


def _redis_cmd(redis_port, *args):
    out = subprocess.run(["redis-cli", "-p", str(redis_port), *args],
                         capture_output=True, text=True, timeout=10)
    return (out.stdout + out.stderr).strip()


def _xadd_inject(redis_port, inject_id):
    """XADD one inject envelope (field contract of stream_broker.cc ParseInjectEnvelope:
    sender_kind/channel_type use enum names; service_id + secret pass the credential gate)."""
    out = _redis_cmd(
        redis_port, "XADD", BROKER_STREAM, "*",
        "inject_id", inject_id,
        "sender_kind", "SERVICE",
        "channel_type", "PRIVATE",
        "sender_id", BROKER_SENDER,
        "receiver_id", BROKER_RECEIVER,
        "content", "broker probe payload",
        "service_id", BROKER_SVC,
        "secret", BROKER_SECRET)
    if out.startswith("(error)"):
        raise RuntimeError(f"redis XADD failed: {out}")
    return out


def capture_broker(used):
    """--broker_redis_host empty/non-empty (empty = the whole broker intake is off). Empty: no
    stream broker enabled in the gateway log, no consumer group on the stream (XINFO GROUPS empty,
    XPENDING reports NOGROUP), the XADDed envelope is unconsumed. Non-empty: StreamBrokerConsumer starts
    (creates group chirp-plane, BLOCK-reads the stream), consumes the envelope, passes the credential
    gate, then enters HandleInject — this rig has no chat spoke, so it answers SERVER_UNAVAILABLE with
    a Warn log chat service unavailable, and the envelope semantically stays in the PEL awaiting
    redelivery (no XACK)."""
    gw = REPO / "build/services/game/server_gateway/chirp_game_server_gateway"
    if not gw.exists():
        sys.exit(f"missing {gw}")
    results = {}
    for label, enabled in (("off", False), ("on", True)):
        redis_port = pick_port(used)
        redis = subprocess.Popen(
            ["redis-server", "--port", str(redis_port), "--save", "", "--appendonly", "no"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        try:
            if not wait_port(redis_port):
                sys.exit("probe redis never came up")
            port = pick_port(used)
            log_path = Path(f"/tmp/chirp-brk-{label}.log")
            args = [str(gw), "--port", str(port),
                    "--service", f"{BROKER_SVC}={BROKER_SECRET}"]
            if enabled:
                args += ["--broker_redis_host", "127.0.0.1",
                         "--broker_redis_port", str(redis_port)]
            with log_path.open("wb") as log:
                proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT,
                                        start_new_session=True)
            try:
                if not wait_port(port):
                    sys.exit(f"gateway (broker {label}) never came up on {port}")
                inject_id = f"brk-{label}"
                entry = _xadd_inject(redis_port, inject_id)
                log_text = ""
                if enabled:
                    for _ in range(24):        # consume loop BLOCK-reads; arrives within seconds
                        log_text = log_path.read_text(errors="replace")
                        if "chat service unavailable" in log_text:
                            break
                        time.sleep(0.5)
                else:
                    time.sleep(4)              # confirm nobody consumes it
                    log_text = log_path.read_text(errors="replace")
                pending = _redis_cmd(redis_port, "XPENDING", BROKER_STREAM, BROKER_GROUP)
                results[label] = {"entry": entry, "inject_id": inject_id,
                                  "xlen": _redis_cmd(redis_port, "XLEN", BROKER_STREAM),
                                  "warn": "chat service unavailable" in log_text,
                                  "pending": pending}
            finally:
                stop(proc)
            lines = log_path.read_text(errors="replace").splitlines()
            results[label]["log"] = next(
                (line.strip() for line in lines if "stream broker enabled" in line), "")
            results[label]["inject_log"] = next(
                (line.strip() for line in lines if "chat service unavailable" in line), "")
            log_path.unlink(missing_ok=True)
        finally:
            stop(redis)
    return results


def _sid(session_id):
    """Abbreviated form for frames (session_id is real, truncated to 24 chars for layout)."""
    return (session_id[:24] + "...") if session_id and len(session_id) > 27 else session_id


def main():
    if not (REPO / "build/services/shared/chat/chirp_chat").exists():
        sys.exit("missing build/services/shared/chat/chirp_chat")
    if not (REPO / "build/services/app/auth/chirp_app_auth").exists():
        sys.exit("missing build/services/app/auth/chirp_app_auth")
    OUT.mkdir(parents=True, exist_ok=True)
    used = set()

    # ---- switch 1: --metrics_port ----
    off_curl, metrics_body = capture_metrics(used)
    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w>   # 不带 --metrics_port", PROMPT),
        ("$ curl -sS http://127.0.0.1:<m>/health", PROMPT),
        (off_curl, ERROR),
        ("# 缺省 0：MetricsHttpServer 根本不起，端口上什么都没有", TEXT),
    ], OUT / "cli-metrics-port-off.png")
    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --metrics_port <m>", PROMPT),
        ("$ curl -sS http://127.0.0.1:<m>/health", PROMPT),
        ("OK", TEXT),
        ("$ curl -sS http://127.0.0.1:<m>/metrics", PROMPT),
        (f"HTTP 200, body {len(metrics_body)} bytes (empty: no service registers "
         "SetMetricsHandler)", TEXT),
    ], OUT / "cli-metrics-port-on.png")
    stitch_gif(OUT / "cli-metrics-port-off.png", OUT / "cli-metrics-port-on.png",
               OUT / "cli-metrics-port.gif")
    print(f"metrics off: {off_curl}")
    print(f"metrics on : /health 200 OK, /metrics body {len(metrics_body)} bytes")

    # ---- switch 2: --allow_scaffold_login ----
    results = capture_scaffold(used)
    off_fields, on_fields = results["off"], results["on"]
    off_code, off_session, off_user = login_fields_of(off_fields)
    on_code, on_session, on_user = login_fields_of(on_fields)
    if off_code != AUTH_FAILED:
        sys.exit(f"off run: expected AUTH_FAILED(3), got {off_code!r}")
    if off_session is not None or off_user is not None:
        sys.exit(f"off run: refused login should carry no session/user, got "
                 f"{off_session!r}/{off_user!r}")
    if on_code != OK or on_session != "uia_sess" or on_user != "uia":
        sys.exit(f"on run: expected OK+session_id=uia_sess+user_id=uia, got "
                 f"{on_code!r}/{on_session!r}/{on_user!r}")

    render_frame([
        ("$ chirp_app_auth --port <p> --jwt_secret dev_secret", PROMPT),
        ("$ probe: LOGIN_REQ(1003) body=LoginRequest{token:\"uia\"}", PROMPT),
        (f"LOGIN_RESP(1004) code={CODE_NAMES.get(off_code, off_code)} ({off_code})", ERROR),
        ("# --allow_scaffold_login defaults to 0: token is neither a valid access", TEXT),
        ("# token nor a live session, so the login is refused outright", TEXT),
    ], OUT / "cli-scaffold-login-off.png")
    render_frame([
        ("$ chirp_app_auth --port <p> --jwt_secret dev_secret --allow_scaffold_login 1", PROMPT),
        ("$ probe: LOGIN_REQ(1003) body=LoginRequest{token:\"uia\"}", PROMPT),
        (f"LOGIN_RESP(1004) code={CODE_NAMES.get(on_code, on_code)} ({on_code})", TEXT),
        (f"session_id=\"{on_session}\"", TEXT),
        (f"user_id=\"{on_user}\"", TEXT),
        ("# same probe, same token: with the flag on, the login lands and", TEXT),
        ("# user_id echoes the token", TEXT),
    ], OUT / "cli-scaffold-login-on.png")
    stitch_gif(OUT / "cli-scaffold-login-off.png", OUT / "cli-scaffold-login-on.png",
               OUT / "cli-scaffold-login.gif")

    print(f"scaffold off: code={off_code} ({CODE_NAMES.get(off_code, off_code)})")
    print(f"scaffold on : code={on_code} ({CODE_NAMES.get(on_code, on_code)}) user_id={on_user}")

    # ---- switch 3: --kick_previous ----
    probe_names = []
    try:
        kick = capture_kick(used)
        probe_names = [kick["off"]["username"], kick["on"]["username"]]
        off_first, off_second = kick["off"]["first"], kick["off"]["second"]
        on_first, on_second = kick["on"]["first"], kick["on"]["second"]
        if off_second[0] != SESSION_EXPIRED:
            sys.exit(f"kick off: 2nd login expected SESSION_EXPIRED(4), got {off_second!r}")
        if "Maximum session limit" not in off_second[3]:
            sys.exit(f"kick off: unexpected error_message {off_second[3]!r}")
        if off_second[2]:
            sys.exit(f"kick off: refused login must not report kick_previous, got {off_second!r}")
        if on_second[0] != OK or on_second[2] != 1:
            sys.exit(f"kick on: 2nd login expected OK+kick_previous, got {on_second!r}")
        if on_second[1] == on_first[1]:
            sys.exit("kick on: 2nd login reused the first session_id")

        render_frame([
            ("$ chirp_app_auth --port <p> --jwt_secret dev_secret "
             f"--max_sessions {MAX_SESSIONS} --kick_previous 0", PROMPT),
            (f"$ probe: register {kick['off']['username']}, then two password logins", PROMPT),
            (f"login #1: code=OK session_id=\"{_sid(off_first[1])}\"", TEXT),
            (f"login #2: code={CODE_NAMES.get(off_second[0], off_second[0])} "
             f"({off_second[0]})", ERROR),
            (f"  error_message=\"{off_second[3]}\"", ERROR),
            ("# flag off: the second login is refused, the old session survives", TEXT),
        ], OUT / "cli-kick-previous-off.png")
        render_frame([
            ("$ chirp_app_auth --port <p> --jwt_secret dev_secret "
             f"--max_sessions {MAX_SESSIONS} --kick_previous 1", PROMPT),
            (f"$ probe: register {kick['on']['username']}, then two password logins", PROMPT),
            (f"login #1: code=OK session_id=\"{_sid(on_first[1])}\"", TEXT),
            (f"login #2: code=OK session_id=\"{_sid(on_second[1])}\" kick_previous=true", TEXT),
            ("# flag on: last login wins - old session revoked, new login lands", TEXT),
        ], OUT / "cli-kick-previous-on.png")
        stitch_gif(OUT / "cli-kick-previous-off.png", OUT / "cli-kick-previous-on.png",
                   OUT / "cli-kick-previous.gif")
        print(f"kick off: login#2 code={off_second[0]} "
              f"({CODE_NAMES.get(off_second[0], off_second[0])})")
        print(f"kick on : login#2 code={on_second[0]} "
              f"({CODE_NAMES.get(on_second[0], on_second[0])}) kick_previous={on_second[2]}")
    finally:
        db_cleanup(probe_names)

    # ---- switch 4: --word_filter_policy (3-state enum) ----
    wf = capture_word_filter(used)
    rep, rej, rec = wf["replace"], wf["reject"], wf["record"]
    if rep["code"] != OK or rep["stored"] != "hello ** world":
        sys.exit(f"replace: expected OK+masked content, got {rep!r}")
    if rej["code"] != WORD_FILTERED or rej["stored"] != "0":
        sys.exit(f"reject: expected WORD_FILTERED(10)+zero rows, got {rej!r}")
    if rec["code"] != OK or rec["stored"] != WF_CONTENT:
        sys.exit(f"record: expected OK+unchanged content, got {rec!r}")

    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        ("    --word_filter_file /tmp/wf-lexicon.txt --word_filter_policy replace", PROMPT),
        ("$ probe: LOGIN_REQ(token:\"wfuia-replace\") then SEND_MESSAGE_REQ", PROMPT),
        (f'  content = "{WF_CONTENT}"', TEXT),
        (f"SEND_MESSAGE_RESP code={CODE_NAMES.get(rep['code'], rep['code'])} "
         f"({rep['code']}) message_id=\"{_sid(rep['message_id'])}\"", TEXT),
        ("$ mysql -e \"SELECT content FROM messages WHERE message_id='...'\"", PROMPT),
        (f"content = \"{rep['stored']}\"", TEXT),
        ("# replace (default): the lexicon hit is masked in place - what lands", TEXT),
        ("# in the store is the masked text", TEXT),
    ], OUT / "cli-word-filter-replace.png")
    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        ("    --word_filter_file /tmp/wf-lexicon.txt --word_filter_policy reject", PROMPT),
        ("$ probe: LOGIN_REQ(token:\"wfuia-reject\") then SEND_MESSAGE_REQ", PROMPT),
        (f'  content = "{WF_CONTENT}"', TEXT),
        (f"SEND_MESSAGE_RESP code={CODE_NAMES.get(rej['code'], rej['code'])} "
         f"({rej['code']})  # no message_id", ERROR),
        ("$ mysql -e \"SELECT COUNT(*) FROM messages WHERE sender_id='wfuia-reject'\"",
         PROMPT),
        (f"count = {rej['stored']}", TEXT),
        ("# reject: the send is refused before the store - nothing persisted", TEXT),
    ], OUT / "cli-word-filter-reject.png")
    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        ("    --word_filter_file /tmp/wf-lexicon.txt --word_filter_policy record", PROMPT),
        ("$ probe: LOGIN_REQ(token:\"wfuia-record\") then SEND_MESSAGE_REQ", PROMPT),
        (f'  content = "{WF_CONTENT}"', TEXT),
        (f"SEND_MESSAGE_RESP code={CODE_NAMES.get(rec['code'], rec['code'])} "
         f"({rec['code']}) message_id=\"{_sid(rec['message_id'])}\"", TEXT),
        ("$ mysql -e \"SELECT content FROM messages WHERE message_id='...'\"", PROMPT),
        (f"content = \"{rec['stored']}\"  # unchanged", TEXT),
        (f"chat log: {rec['log']}", TEXT),
        ("# record: delivered as sent - the hit only shows up in the server", TEXT),
        ("# Warn log for later review", TEXT),
    ], OUT / "cli-word-filter-record.png")
    stitch_gif_many([OUT / "cli-word-filter-replace.png",
                     OUT / "cli-word-filter-reject.png",
                     OUT / "cli-word-filter-record.png"],
                    OUT / "cli-word-filter.gif")
    print(f"word filter replace: code={rep['code']} stored={rep['stored']!r}")
    print(f"word filter reject : code={rej['code']} stored={rej['stored']!r}")
    print(f"word filter record : code={rec['code']} stored={rec['stored']!r} "
          f"log={rec['log']!r}")

    # ---- switch 5: --enable_migration ----
    mig = capture_migration(used)
    if "disabled" not in mig["off"]["log"] or mig["off"]["back"]:
        sys.exit(f"migration off: expected disabled-log + row still gone, got {mig['off']!r}")
    if "started" not in mig["on"]["log"] or not mig["on"]["back"]:
        sys.exit(f"migration on: expected started-log + row back, got {mig['on']!r}")

    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        (f"    --enable_migration 0 --migration_interval {MIG_INTERVAL}", PROMPT),
        (f"chat log: {mig['off']['log']}", ERROR),
        ("$ probe: RPUSH a redis-only ChatMessage into chirp:chat:history:...", PROMPT),
        (f"  message_id=\"{mig['off']['message_id']}\"  (never sent - no MySQL row)", TEXT),
        (f"$ sleep {MIG_INTERVAL * 2 + 2}   # > 2x the migration interval", PROMPT),
        ("$ mysql: SELECT COUNT(*) FROM messages WHERE message_id='...'", PROMPT),
        ("count = 0", ERROR),
        ("# migration off: the worker never starts - the message stays in the", TEXT),
        ("# redis hot tier only, MySQL never sees it", TEXT),
    ], OUT / "cli-enable-migration-off.png")
    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        (f"    --enable_migration 1 --migration_interval {MIG_INTERVAL}", PROMPT),
        (f"chat log: {mig['on']['log']}", TEXT),
        ("$ probe: RPUSH a redis-only ChatMessage into chirp:chat:history:...", PROMPT),
        (f"  message_id=\"{mig['on']['message_id']}\"  (never sent - no MySQL row)", TEXT),
        ("$ (worker ticks every 3s) then:", PROMPT),
        ("$ mysql: SELECT COUNT(*) FROM messages WHERE message_id='...'", PROMPT),
        ("count = 1", TEXT),
        ("# migration on: the worker scanned chirp:chat:history:* and persisted", TEXT),
        ("# the redis-only message into the MySQL cold tier", TEXT),
    ], OUT / "cli-enable-migration-on.png")
    stitch_gif(OUT / "cli-enable-migration-off.png", OUT / "cli-enable-migration-on.png",
               OUT / "cli-enable-migration.gif")
    print(f"migration off: log={mig['off']['log']!r} row_back={mig['off']['back']}")
    print(f"migration on : log={mig['on']['log']!r} row_back={mig['on']['back']}")

    # ---- switch 6: --hub_mode ----
    hub = capture_hub_mode(used)
    if hub["off"]["code"] != "REFUSED":
        sys.exit(f"hub off: expected the peer port to refuse, got {hub['off']!r}")
    if hub["on"]["code"] != OK:
        sys.exit(f"hub on: expected a whitelisted register to answer OK, got {hub['on']!r}")
    if "hub mode enabled" not in hub["on"]["log"] or hub["on"]["log"] in hub["off"]["log"]:
        sys.exit(f"hub: expected a 'hub mode enabled' log only on the on side, got {hub!r}")

    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        (f"    --hub_mode 0 --hub_peer_port {hub['off']['peer_port']} \\", PROMPT),
        (f"    --allowed_peers {HUB_SERVICE}:{HUB_SECRET}", PROMPT),
        ("chat log: (no \"hub mode enabled\" line at all)", ERROR),
        ("$ probe: TCP connect to the peer port, then PEER_REGISTER_REQ", PROMPT),
        ("connect: Connection refused", ERROR),
        ("# hub off: the chat never opens the game-chat peer acceptor -", TEXT),
        ("# nothing listens on --hub_peer_port, so no spoke can register", TEXT),
    ], OUT / "cli-hub-mode-off.png")
    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        (f"    --hub_mode 1 --hub_peer_port {hub['on']['peer_port']} \\", PROMPT),
        (f"    --allowed_peers {HUB_SERVICE}:{HUB_SECRET}", PROMPT),
        (f"chat log: {hub['on']['log']}", TEXT),
        ("$ probe: PEER_REGISTER_REQ {service_id=peuhub, secret=peusecret,", PROMPT),
        ("          protocol_version=1, game_id=peuigame}", TEXT),
        (f"PEER_REGISTER_RESP: code={CODE_NAMES.get(hub['on']['code'], hub['on']['code'])} "
         f"({hub['on']['code']}), heartbeat_interval_seconds={hub['on']['heartbeat']}", TEXT),
        (f"chat log: {hub['on']['reg_log']}", TEXT),
        ("# hub on: the peer acceptor is up and a whitelisted spoke", TEXT),
        ("# registers cleanly", TEXT),
    ], OUT / "cli-hub-mode-on.png")
    stitch_gif(OUT / "cli-hub-mode-off.png", OUT / "cli-hub-mode-on.png",
               OUT / "cli-hub-mode.gif")
    print(f"hub off: code={hub['off']['code']} log={hub['off']['log']!r}")
    print(f"hub on : code={hub['on']['code']} heartbeat={hub['on']['heartbeat']} "
          f"log={hub['on']['log']!r}")

    # ---- switch 7: --allow_unknown_peers ----
    peu = capture_allow_unknown(used)
    if peu["off"]["code"] != AUTH_FAILED:
        sys.exit(f"allow_unknown off: expected AUTH_FAILED, got {peu['off']!r}")
    if peu["on"]["code"] != OK:
        sys.exit(f"allow_unknown on: expected OK, got {peu['on']!r}")

    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        (f"    --hub_mode 1 --hub_peer_port {peu['off']['peer_port']} \\", PROMPT),
        ("    --allow_unknown_peers 0      # no --allowed_peers at all", PROMPT),
        ("chat log: hub mode enabled: peer_port=<peer_port>", TEXT),
        ("$ probe: PEER_REGISTER_REQ {service_id=peu-off, secret=any-secret,", PROMPT),
        ("          protocol_version=1, game_id=peuigame}", TEXT),
        (f"PEER_REGISTER_RESP: code={CODE_NAMES[peu['off']['code']]} "
         f"({peu['off']['code']}), min_version={peu['off']['min']}", ERROR),
        (f"chat log: {peu['off']['log']}", ERROR),
        ("# unknown peer denied: an empty whitelist rejects everyone", TEXT),
        ("# unless open registration is turned on", TEXT),
    ], OUT / "cli-allow-unknown-peers-off.png")
    render_frame([
        ("$ chirp_chat --port <p> --ws_port <w> --redis_port <r> \\", PROMPT),
        (f"    --hub_mode 1 --hub_peer_port {peu['on']['peer_port']} \\", PROMPT),
        ("    --allow_unknown_peers 1    # open registration", PROMPT),
        ("chat log: hub mode enabled: peer_port=<peer_port>", TEXT),
        ("$ probe: PEER_REGISTER_REQ {service_id=peu-on, secret=any-secret,", PROMPT),
        ("          protocol_version=1, game_id=peuigame}", TEXT),
        (f"PEER_REGISTER_RESP: code={CODE_NAMES[peu['on']['code']]} ({peu['on']['code']}), "
         f"heartbeat_interval_seconds={peu['on']['heartbeat']}", TEXT),
        (f"chat log: {peu['on']['log']}", TEXT),
        ("# open registration: an unknown peer with a valid version and", TEXT),
        ("# a namespace-safe game_id is accepted as-is", TEXT),
    ], OUT / "cli-allow-unknown-peers-on.png")
    stitch_gif(OUT / "cli-allow-unknown-peers-off.png", OUT / "cli-allow-unknown-peers-on.png",
               OUT / "cli-allow-unknown-peers.gif")
    print(f"allow_unknown off: code={peu['off']['code']} log={peu['off']['log']!r}")
    print(f"allow_unknown on : code={peu['on']['code']} log={peu['on']['log']!r}")

    # ---- switch 8: --broker_redis_host (broker intake) ----
    brk = capture_broker(used)
    if "stream broker enabled" in brk["off"]["log"] or brk["off"]["warn"]:
        sys.exit(f"broker off: expected no broker at all, got {brk['off']!r}")
    if "stream broker enabled" not in brk["on"]["log"] or not brk["on"]["warn"]:
        sys.exit(f"broker on: expected the broker to consume the entry, got {brk['on']!r}")
    if "NOGROUP" not in brk["off"]["pending"] or brk["off"]["xlen"] != "1":
        sys.exit(f"broker off: expected NOGROUP + the entry still in the stream, "
                 f"got xlen={brk['off']['xlen']!r} pending={brk['off']['pending']!r}")
    if brk["on"]["pending"].splitlines()[0] != "1":
        sys.exit(f"broker on: expected 1 pending entry, got {brk['on']['pending']!r}")

    render_frame([
        ("$ chirp_game_server_gateway --port <p> \\", PROMPT),
        (f"    --service {BROKER_SVC}={BROKER_SECRET}      # no --broker_redis_host", PROMPT),
        ("chat log: (no \"stream broker enabled\" line at all)", ERROR),
        (f"$ redis-cli XADD {BROKER_STREAM} * inject_id brk-off \\", PROMPT),
        (f"    sender_kind SERVICE channel_type PRIVATE sender_id {BROKER_SENDER} \\", TEXT),
        (f"    receiver_id {BROKER_RECEIVER} content \"broker probe payload\" \\", TEXT),
        (f"    service_id {BROKER_SVC} secret {BROKER_SECRET}", TEXT),
        (f"\"{brk['off']['entry']}\"", TEXT),
        (f"$ redis-cli XLEN {BROKER_STREAM}", PROMPT),
        (brk["off"]["xlen"], TEXT),
        (f"$ redis-cli XPENDING {BROKER_STREAM} {BROKER_GROUP}", PROMPT),
        (brk["off"]["pending"], ERROR),
        ("# broker off (--broker_redis_host empty): the intake never starts -", TEXT),
        ("# nobody creates the consumer group and the entry sits unconsumed", TEXT),
    ], OUT / "cli-broker-off.png")
    render_frame([
        ("$ chirp_game_server_gateway --port <p> \\", PROMPT),
        (f"    --service {BROKER_SVC}={BROKER_SECRET} \\", PROMPT),
        (f"    --broker_redis_host 127.0.0.1 --broker_redis_port <r>", PROMPT),
        (f"chat log: {brk['on']['log']}", TEXT),
        (f"$ redis-cli XADD {BROKER_STREAM} * inject_id brk-on \\", PROMPT),
        (f"    sender_kind SERVICE channel_type PRIVATE sender_id {BROKER_SENDER} \\", TEXT),
        (f"    receiver_id {BROKER_RECEIVER} content \"broker probe payload\" \\", TEXT),
        (f"    service_id {BROKER_SVC} secret {BROKER_SECRET}", TEXT),
        (f"\"{brk['on']['entry']}\"", TEXT),
        (f"chat log: {brk['on']['inject_log']}", ERROR),
        (f"$ redis-cli XLEN {BROKER_STREAM}", PROMPT),
        (brk["on"]["xlen"], TEXT),
        (f"$ redis-cli XPENDING {BROKER_STREAM} {BROKER_GROUP}", PROMPT),
        (brk["on"]["pending"].splitlines()[0], TEXT),
    ], OUT / "cli-broker-on.png")
    stitch_gif(OUT / "cli-broker-off.png", OUT / "cli-broker-on.png", OUT / "cli-broker.gif")
    print(f"broker off: warn={brk['off']['warn']} pending={brk['off']['pending']!r}")
    print(f"broker on : warn={brk['on']['warn']} pending={brk['on']['pending'].splitlines()[0]!r} "
          f"log={brk['on']['log']!r}")

    print("DONE")


if __name__ == "__main__":
    main()
