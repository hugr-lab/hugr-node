#!/usr/bin/env python3
"""A person's Flight client on one node (spec 067): it renews its token as a driver does, on one connection.

Usage: renewed_client.py <node uri> <token endpoint> <files url>
The IdP's tokens live 15 s. One line per step: `<step> <what the person's own secret read, or the refusal>`.
"""
import json
import sys
import threading
import time
import urllib.parse
import urllib.request

import pyarrow.flight as fl

URI, TOKENS, FILES = sys.argv[1:4]
LIFE = 15


def token():
    form = {"grant_type": "password", "client_id": "acl-door", "username": "alice", "password": "alice-pass",
            "scope": "openid"}
    with urllib.request.urlopen(TOKENS, urllib.parse.urlencode(form).encode(), timeout=20) as answer:
        body = json.load(answer)
    if body["expires_in"] not in (LIFE - 1, LIFE):  # whole seconds: one less when a second ends meanwhile
        sys.exit(f"the IdP's tokens live {body['expires_in']} s, not {LIFE}")
    return body["access_token"], time.time() + body["expires_in"]


def varint(n):
    out = b""
    while True:
        low = n & 0x7F
        n >>= 7
        out += bytes([low | (0x80 if n else 0)])
        if not n:
            return out


def field(number, payload):
    return varint((number << 3) | 2) + varint(len(payload)) + payload


jar = {}


class Cookies(fl.ClientMiddleware):
    """The door's cookies kept and sent back: every call is on one session."""

    def sending_headers(self):
        return {"cookie": "; ".join(f"{k}={v}" for k, v in jar.items())} if jar else {}

    def received_headers(self, headers):
        for key, values in headers.items():
            if key.lower() == "set-cookie":
                for item in values:
                    name, value = item.split(";")[0].split("=", 1)
                    jar[name.strip()] = value


class Factory(fl.ClientMiddlewareFactory):
    def start_call(self, info):
        return Cookies()


client = fl.FlightClient(URI, middleware=[Factory()])


def ask(bearer, sql):
    command = field(1, b"type.googleapis.com/arrow.flight.protocol.sql.CommandStatementQuery") + field(
        2, field(1, sql.encode()))
    options = fl.FlightCallOptions(headers=[(b"authorization", b"Bearer " + bearer.encode())], timeout=60)
    try:
        info = client.get_flight_info(fl.FlightDescriptor.for_command(command), options)
        rows = client.do_get(info.endpoints[0].ticket, options).read_all().column(0).to_pylist()
        return ",".join(str(row) for row in rows)
    except (fl.FlightError, OSError, ValueError) as refused:
        return "refused: " + " ".join(str(refused).split())


def read(*names):
    return f"SELECT content FROM read_text([{', '.join(repr(FILES + name) for name in names)}])"


def until(moment):
    time.sleep(max(0, moment - time.time()))


ONE = "SELECT 1"

first, first_ends = token()
ask(first, ONE)  # the cookies come back from here on
ask(first, ONE)
opened = dict(jar)
print("first", ask(first, read("/a.txt")), flush=True)

# the client does not renew: the session goes on (its token is judged at the connect), the person's secrets end
until(first_ends + 2)
print("goes-on", ask(first, ONE), flush=True)
print("ended", ask(first, read("/a.txt")), flush=True)

# it renews after the grant ended
second, second_ends = token()
print("revived", ask(second, read("/b.txt")), flush=True)

# it renews in time, by a call that reads nothing; the read comes after the older token's end
until(second_ends - 5)
third, third_ends = token()
ask(third, ONE)
until(second_ends + 2)
print("kept", ask(third, read("/c.txt")), flush=True)

# a statement of the older token runs while a call renews
until(third_ends - 7)
answers = []
running = threading.Thread(target=lambda: answers.append(ask(third, read("/slow.txt", "/d.txt"))))
running.start()
time.sleep(1)
fourth, _ = token()
ask(fourth, ONE)
running.join()
print("across", answers[0], flush=True)
print("after", ask(fourth, read("/e.txt")), flush=True)
print("one-session", all(jar.get(name) == value for name, value in opened.items() if "session_id" in name), flush=True)
