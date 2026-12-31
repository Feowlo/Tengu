#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host check of the downloads through the PS5's browser and from Mega (headless/browser_download,
headless/eglantineps5/browser_download.cpp).

Builds headless/browser_download_check.cpp and the real helper with a made-up browser
(watch_fake.c), and plays everything around them on this machine's loopback: the console's ELF
loader, the file hosts (one https server for every name, with a certificate made here) and Mega's
API and storage, with files encrypted by the openssl program. Nothing goes to the internet.

Needs a C and a C++20 compiler, the openssl program, and the headers of libcurl, OpenSSL and
nlohmann/json; CURL_INCLUDE and JSON_INCLUDE name other places for them, CURL_LIBRARY and
CRYPTO_LIBRARY the libraries. Without the headers it says so and is skipped."""
from pathlib import Path
import base64
import http.server
import json
import os
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
HEADLESS = ROOT / "headless"
HOSTS = ["www.modhost.com", "cdn.modhost.com", "www.nexusmods.com", "files.nexus-cdn.com", "ads.other.net", "mirror.other.net", "drive.google.com",
         "drive.usercontent.google.com", "g.api.mega.co.nz", "gfs1.userstorage.mega.co.nz"]


def b64(data):
    return base64.urlsafe_b64encode(data).decode().rstrip("=")


def openssl(cipher, key, data, iv=None, decrypt=False):
    command = ["openssl", "enc", f"-{cipher}", "-K", key.hex(), "-nopad"]
    command += ["-iv", iv.hex()] if iv is not None else []
    return subprocess.run(command + (["-d"] if decrypt else []), input=data, stdout=subprocess.PIPE, check=True).stdout


def seal(data, key, nonce):
    """A file as Mega keeps it, and its 32-byte key: the AES key mixed with nonce and checksum."""
    sums = bytes(16)
    at, piece = 0, 0
    while at < len(data):
        piece = min(piece + 0x20000, 0x100000)
        chunk = data[at:at + piece]
        chunk += bytes(-len(chunk) % 16)
        last = openssl("aes-128-cbc", key, chunk, nonce * 2)[-16:]
        sums = openssl("aes-128-ecb", key, bytes(a ^ b for a, b in zip(sums, last)))
        at += piece
    words = struct.unpack(">4I", sums)
    rest = nonce + struct.pack(">2I", words[0] ^ words[1], words[2] ^ words[3])
    return openssl("aes-128-ctr", key, data, nonce + bytes(8)), bytes(a ^ b for a, b in zip(key, rest)) + rest


def attributes(name, key):
    text = b"MEGA" + json.dumps({"n": name}, ensure_ascii=False).encode()
    return b64(openssl("aes-128-cbc", key, text + bytes(-len(text) % 16), bytes(16)))


class Mega:
    def __init__(self, data):
        self.data = data
        self.key, nonce = bytes(range(16)), bytes(range(100, 108))
        self.sealed, self.file_key = seal(data, self.key, nonce)
        self.folder_key = bytes(range(50, 66))
        self.file = f"https://mega.nz/file/FILE0001#{b64(self.file_key)}"
        self.folder = f"https://mega.nz/folder/FOLD0001#{b64(self.folder_key)}"
        self.asked = {}

    def answer(self, query, question):
        size, at = len(self.data), attributes("Mä Mod.zip", self.key)
        if question["a"] == "f":
            assert "n=FOLD0001" in query
            sealed = b64(openssl("aes-128-ecb", self.folder_key, self.file_key))
            node = lambda h, p, name: {"h": h, "p": p, "t": 0, "s": size, "a": attributes(name, self.key),
                                       "k": f"OTHER001:{b64(bytes(32))}/FOLD0001:{sealed}"}
            return [{"f": [{"h": "ROOT0001", "p": "", "t": 1, "a": "x", "k": "x"},
                           {"h": "SUBF0001", "p": "ROOT0001", "t": 1, "a": "x", "k": "x"},
                           node("NODE0001", "ROOT0001", "One.zip"), node("NODE0002", "SUBF0001", "Two.7z"),
                           node("NODE0003", "SUBF0001", "readme.txt")]}]
        assert question["a"] == "g" and question["g"] == 1 and question["ssl"] == 2
        handle = question.get("p") or question["n"]
        if handle == "GONE0001":
            return [-9]
        if handle == "LIMIT001":
            return [{"e": -17, "tl": 3000}]
        scheme = "http" if handle == "PLAIN001" else "https"
        return [{"s": size, "at": at, "g": f"{scheme}://gfs1.userstorage.mega.co.nz/dl/{handle}"}]

    def part(self, path):
        """What the storage sends for /dl/<handle>[/<from>-<to>]: status, headers, body, where it breaks off."""
        pieces = path.split("/")[2:]
        handle, begin = pieces[0], 0
        self.asked[handle] = self.asked.get(handle, 0) + 1
        if len(pieces) > 1:
            begin, end = map(int, pieces[1].split("-"))
            assert end == len(self.data) - 1
        body = self.sealed
        if handle == "DAMAGED1":
            body = body[:3000000] + bytes([body[3000000] ^ 1]) + body[3000001:]
        if handle == "FILE0001" and self.asked[handle] == 1:
            return 200, {}, body[begin:], 2000000
        if handle == "LIMIT002" and self.asked[handle] == 1:
            return 200, {}, body[begin:], 3000000
        if handle == "LIMIT002" and self.asked[handle] == 2:
            return 509, {"X-MEGA-Time-Left": "7200"}, b"", None
        if handle == "LIMIT003":  # every time: it breaks off, then the limit
            if self.asked[handle] % 2:
                return 200, {}, body[begin:], 3000000
            return 509, {"X-MEGA-Time-Left": "7200"}, b"", None
        return 200, {}, body[begin:], None


class Hosts(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    plain = b""
    mega = None
    once = set()

    def log_message(self, *arguments):
        pass

    def send(self, status, headers, body, stop=None, slow=False):
        self.send_response(status)
        if "Content-Length" not in headers and "Transfer-Encoding" not in headers:
            headers = {**headers, "Content-Length": str(len(body))}
        for name, value in headers.items():
            if value is not None:
                self.send_header(name, value)
        self.end_headers()
        body = body[:stop] if stop is not None else body
        try:
            for at in range(0, len(body), 65536):
                self.wfile.write(body[at:at + 65536])
                if slow:
                    time.sleep(0.03)
        except OSError:
            self.close_connection = True
        if stop is not None:
            self.close_connection = True

    def file(self, body, headers=None, ranges=True, stop=None, slow=False):
        headers = {"Content-Type": "application/octet-stream", "ETag": '"1"', **(headers or {})}
        asked = self.headers.get("Range")
        if asked and ranges:
            begin, end = asked.removeprefix("bytes=").split("-")
            begin, end = int(begin), min(int(end or len(body) - 1), len(body) - 1)
            headers["Content-Range"] = f"bytes {begin}-{end}/{len(body)}"
            return self.send(206, headers, body[begin:end + 1], stop, slow)
        return self.send(200, headers, body, stop, slow)

    def do_POST(self):
        assert self.headers["Host"] == "g.api.mega.co.nz"
        question = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert self.mega.file.split("#")[1] not in self.path + json.dumps(question)
        self.send(200, {}, json.dumps(self.mega.answer(self.path, question[0])).encode())

    def do_GET(self):
        assert self.headers["Cookie"] is None and self.headers["Referer"] is None
        host, path = self.headers["Host"], self.path.split("?")[0]
        html = {"Content-Type": "text/html; charset=utf-8"}
        whole = self.headers.get("Range") != "bytes=0-63"
        if host == "gfs1.userstorage.mega.co.nz":
            return self.send(*self.mega.part(self.path))
        if host in ("www.modhost.com", "www.nexusmods.com", "drive.google.com"):
            return self.send(200, html, b"<!doctype html><title>Wait 5 seconds</title>")
        if host == "drive.usercontent.google.com":
            if "confirm=t" not in self.path:
                return self.send(200, html, b"<html>Google Drive can't scan this file for viruses")
            return self.file(self.plain, {"Content-Disposition": 'attachment; filename="From Drive.zip"'})
        what = path.split("/")[1]
        if what in ("get", "f", "Setup.zip"):
            return self.file(b"7z\xbc\xaf\x27\x1c" + bytes(5000) if path.endswith(".7z") else self.plain)
        if what == "hop":
            return self.send(302, {"Location": "/hop2/Big%20Mod.zip"}, b"<html>moved")
        if what == "hop2":
            return self.send(301, {"Location": "https://mirror.other.net/f/Big%20Mod.zip"}, b"")
        if what == "slow":
            return self.file(self.plain, slow=whole)
        if what.startswith("drops"):
            first = whole and what not in self.once
            if first:
                self.once.add(what)
            return self.file(self.plain, ranges=what == "drops" or not whole, stop=1000000 if first else None)
        if what == "tohttp":
            return self.send(302, {"Location": "http://cdn.modhost.com/get/Big.zip"}, b"")
        if what == "tohome":
            return self.send(302, {"Location": "https://192.168.1.1/get/Big.zip"}, b"")
        if what == "loop":
            return self.send(302, {"Location": self.path}, b"")
        if what == "signin":
            return self.send(403, html, b"<html>Sign in")
        if what == "form":
            return self.send(405, {}, b"")
        if what == "gone":
            return self.send(404, html, b"<html>Gone")
        if what == "page" or (what == "once" and whole):
            return self.send(200, html, b"<html>The file's page")
        if what == "fake":
            return self.file(b"\n<html>not an archive</html>" * 9, {"Content-Type": "application/zip"}) \
                if False else self.file(b"MZ" + bytes(500))
        if what == "huge":
            return self.send(206, {"Content-Range": f"bytes 0-63/{1 << 40}"}, self.plain[:64])
        if what == "once":
            return self.file(self.plain)
        if what == "endless":
            if not whole:
                return self.send(200, {"Transfer-Encoding": "identity", "Connection": "close"}, self.plain[:3000], 3000)
            return self.send(200, {"Transfer-Encoding": "identity", "Connection": "close"}, self.plain, len(self.plain))
        self.send(404, html, b"")


class Loader(threading.Thread):
    """The console's ELF loader: a program up to the end of its section table, then its connection."""

    def __init__(self, work):
        super().__init__(daemon=True)
        self.work, self.children, self.listener = work, [], socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]

    def run(self):
        while True:
            try:
                connection, _ = self.listener.accept()
            except OSError:
                return
            data = b""
            while len(data) < 64:
                data += connection.recv(64 - len(data))
            size = struct.unpack_from("<Q", data, 40)[0] + 64 * struct.unpack_from("<H", data, 60)[0]
            while len(data) < size:
                data += connection.recv(min(65536, size - len(data)))
            program = self.work / f"loaded-{len(self.children)}.elf"
            program.write_bytes(data)
            program.chmod(0o755)
            self.children.append(subprocess.Popen([program], stdin=connection, stdout=connection, close_fds=True))
            connection.close()

    def all_gone(self, seconds=10):
        end = time.time() + seconds
        while any(child.poll() is None for child in self.children) and time.time() < end:
            time.sleep(0.05)
        return all(child.poll() is not None for child in self.children)


def certificate(work):
    (work / "names").write_text("subjectAltName=" + ",".join(f"DNS:{host}" for host in HOSTS) + "\n")
    quiet = {"check": True, "stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=check",
                    "-keyout", work / "ca.key", "-out", work / "ca.pem"], **quiet)
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=hosts",
                    "-keyout", work / "host.key", "-out", work / "host.csr"], **quiet)
    subprocess.run(["openssl", "x509", "-req", "-in", work / "host.csr", "-CA", work / "ca.pem", "-CAkey", work / "ca.key",
                    "-CAcreateserial", "-days", "2", "-extfile", work / "names", "-out", work / "host.pem"], **quiet)


def main():
    cc, cxx = (shutil.which(os.environ.get(name, "")) or shutil.which(a) or shutil.which(b)
               for name, a, b in (("CC", "clang-18", "cc"), ("CXX", "clang++-18", "c++")))
    includes = [f"-I{HEADLESS}"]
    includes += [f"-I{os.environ[name]}" for name in ("CURL_INCLUDE", "JSON_INCLUDE") if os.environ.get(name)]
    probe = "#include <curl/curl.h>\n#include <openssl/evp.h>\n#include <nlohmann/json.hpp>\n"
    if not cc or not cxx or not shutil.which("openssl") or subprocess.run(
            [cxx, "-x", "c++", "-std=c++20", *includes, "-fsyntax-only", "-"], input=probe.encode(),
            stderr=subprocess.DEVNULL).returncode:
        print("check-browser-download: SKIPPED (needs the headers of libcurl, OpenSSL and nlohmann/json, and openssl)")
        return 0
    with tempfile.TemporaryDirectory(prefix="browser-download-") as folder:
        work = Path(folder)
        for name in ("fake", "drive", "data"):
            (work / name).mkdir()
        warnings = ["-O1", "-g", "-Wall", "-Wextra", "-Werror"]
        checks = ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]
        source = HEADLESS / "browser_download"
        subprocess.run([cc, "-std=c11", "-D_GNU_SOURCE", *warnings, "-static", "-DHELPER_REST_MS=1", source / "helper.c",
                        source / "watch_fake.c", "-o", work / "helper.elf"], check=True)
        subprocess.run([sys.executable, ROOT / "tools/validate-loader-elf.py", work / "helper.elf"], check=True)
        subprocess.run([cc, "-std=c11", "-D_GNU_SOURCE", *warnings, *checks, "-DREMOTE_HTTP_HOST=1", "-DFETCH_TEST=1",
                        *includes, "-c", source / "fetch.c", "-o", work / "fetch.o"], check=True)
        subprocess.run([cxx, "-std=c++20", *warnings, *checks, "-DBROWSER_TEST_SECOND=100", *includes,
                        HEADLESS / "browser_download_check.cpp", HEADLESS / "eglantineps5/browser_download.cpp",
                        source / "mega.cpp", work / "fetch.o", os.environ.get("CURL_LIBRARY", "-lcurl"),
                        os.environ.get("CRYPTO_LIBRARY", "-lcrypto"), "-pthread", "-o", work / "check"], check=True)
        pattern = bytes(range(251)) * 4001
        Hosts.plain = (b"PK\x03\x04" + pattern * 3)[:3000000]
        mega = Hosts.mega = Mega((b"PK\x03\x04" + pattern * 6)[:5300003])
        (work / "data/plain.zip").write_bytes(Hosts.plain)
        (work / "data/mega.zip").write_bytes(mega.data)
        (work / "data/mega.sealed").write_bytes(mega.sealed)
        certificate(work)
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Hosts)
        server.daemon_threads = True
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(work / "host.pem", work / "host.key")
        server.socket = context.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        os.environ["BROWSER_FAKE"] = str(work / "fake")
        loader = Loader(work)
        loader.start()
        environment = {**os.environ, "WORK": str(work / "drive"), "DATA": str(work / "data"), "HELPER": str(work / "helper.elf"),
                       "LOADER_PORT": str(loader.port), "FETCH_TEST_HOME": "1", "FETCH_TEST_CA": str(work / "ca.pem"),
                       "FETCH_TEST_TO": f"::127.0.0.1:{server.server_address[1]}", "MEGA_FILE": mega.file,
                       "MEGA_FOLDER": mega.folder}
        log = b""
        try:
            for mode in ("rules", "guard", "browser", "loading", "mega", "kill-loading", "after-kill", "kill-waiting"):
                # "guard": without the test's way around it, no connection to this machine is made.
                own = {name: value for name, value in environment.items() if mode != "guard" or name != "FETCH_TEST_HOME"}
                process = subprocess.Popen([work / "check", mode], env=own, stdout=subprocess.PIPE, stderr=open(work / "log", "wb"))
                if mode.startswith("kill"):
                    if process.stdout.readline() != b"now\n":
                        raise AssertionError(mode)
                    process.send_signal(signal.SIGKILL)
                    process.wait()
                    print(f"browser_download_check {mode}: killed")
                    if mode == "kill-waiting" and not (loader.all_gone() and (work / "fake/closed").exists()):
                        raise AssertionError("the helper stayed, or left the browser open")
                else:
                    output, _ = process.communicate(timeout=300)
                    if process.returncode:
                        print((work / "log").read_text(errors="replace")[-6000:])
                        return 1
                    print(output.decode(), end="")
                log += (work / "log").read_bytes()
                if not loader.all_gone():
                    raise AssertionError("a helper is still running")
            # No address, token or key in any log.
            log += (work / "fake/log").read_bytes()
            for secret in (b"SECRET", b"https://", mega.file.split("#")[1].encode(), mega.folder.split("#")[1].encode()):
                assert secret not in log, secret
        finally:
            server.shutdown()
            loader.listener.close()
            for child in loader.children:
                if child.poll() is None:
                    child.kill()
        print("check-browser-download: passed")
        return 0


if __name__ == "__main__":
    sys.exit(main())
