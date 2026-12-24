#!/usr/bin/env python3
"""Provision Observore MQTT during an uplink visit on a trusted LAN."""
import argparse
import getpass
import http.client
import json
import os
import pathlib
import stat
import urllib.parse


def settings(args):
    if args.disable:
        return {"disable": True}
    if not args.broker:
        raise ValueError("Specify --broker or --disable")
    if args.port is not None and not 1 <= args.port <= 65535:
        raise ValueError("Invalid port")
    if args.credentials:
        with args.credentials.open() as f:
            info = os.fstat(f.fileno())
            if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
                raise ValueError("Credentials must be an owner-only file (chmod 600)")
            lines = f.read().splitlines()
        if len(lines) != 2:
            raise ValueError("Expected two lines, username then password")
        user, password = lines
    else:
        user = input("MQTT username: ")
        password = getpass.getpass("MQTT password: ") if user else ""
    if not user and password:
        raise ValueError("Missing username")
    return dict(host=args.broker, port=args.port or (8883 if args.tls else 1883),
                tls=args.tls, prefix=args.prefix, username=user, password=password)


def configure(host, password, data):
    # Do not follow redirects, use system proxies, or log the login URL.
    def post(path, body, headers):
        conn = http.client.HTTPConnection(host, timeout=12)
        try:
            conn.request("POST", path, body, headers)
            response = conn.getresponse()
            if response.status != 200 or not json.load(response).get("ok"):
                raise RuntimeError(f"Console rejected request (HTTP {response.status})")
            return response.getheader("Set-Cookie", "").partition(";")[0]
        finally:
            conn.close()

    cookie = post("/api/login?" + urllib.parse.urlencode({"password": password}), b"", {})
    if not cookie:
        raise RuntimeError("No authenticated console session")
    post("/api/mqtt", json.dumps(data, ensure_ascii=False).encode(),
         {"Cookie": cookie, "Content-Type": "application/json"})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("node", help="Observore hostname or IP")
    parser.add_argument("--broker")
    parser.add_argument("--port", type=int)
    parser.add_argument("--tls", action="store_true")
    parser.add_argument("--prefix", default="homeassistant")
    parser.add_argument("--credentials", type=pathlib.Path)
    parser.add_argument("--disable", action="store_true")
    args = parser.parse_args()
    try:
        data = settings(args)
        configure(args.node, getpass.getpass("Console password: "), data)
    except (OSError, ValueError, RuntimeError, http.client.HTTPException) as error:
        parser.exit(1, f"Setup failed ({type(error).__name__}). Check node access, file permissions and login.\n")
    print("Settings saved. Check the broker for discovery during the next uplink.")


if __name__ == "__main__":
    main()
