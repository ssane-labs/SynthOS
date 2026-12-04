"""A small IMAP4 and SMTP server for the mail tests in tests/run.sh: one user (test@example.com, password secret),
folders in memory, and SMTP delivers every message into INBOX. usage: mailserver.py IMAP_PORT SMTP_PORT"""
import base64
import re
import socketserver
import sys
import threading
import time

USER, PASS = "test@example.com", "secret"


def msg(frm, subj, body, extra=""):
    return (f"From: {frm}\r\nTo: {USER}\r\nSubject: {subj}\r\nDate: Thu, 03 Dec 2026 09:15:00 +0300\r\n"
            f"{extra}\r\n{body}").encode()


koi = base64.b64encode("Привет из KOI8".encode("koi8-r")).decode()
html = base64.b64encode(b"<html><body><p>Hello <b>HTML</b> world</p><p>Second &amp; last</p></body></html>").decode()
mixed = ("--B1\r\nContent-Type: multipart/alternative; boundary=\"B2\"\r\n\r\n"
         "--B2\r\nContent-Type: text/html; charset=utf-8\r\nContent-Transfer-Encoding: base64\r\n\r\n" + html +
         "\r\n--B2--\r\n--B1\r\nContent-Type: application/pdf; name=\"report.pdf\"\r\n"
         "Content-Disposition: attachment; filename=\"report.pdf\"\r\nContent-Transfer-Encoding: base64\r\n\r\n"
         "JVBERi0xLjQK\r\n--B1--\r\n")
cp1251 = (b"From: Petr <petr@example.ru>\r\nTo: " + USER.encode() + b"\r\nSubject: =?windows-1251?B?" +
          base64.b64encode("Отчёт".encode("cp1251")) + b"?=\r\nDate: Fri, 04 Dec 2026 08:00:00 +0000\r\n"
          b"Content-Type: text/plain; charset=windows-1251\r\n\r\n" + "Текст в Windows-1251.".encode("cp1251"))
folders = {
    "INBOX": [
        {"uid": 1, "flags": {"\\Seen"},
         "data": msg("Alice <alice@example.com>", "Lunch on Friday?", "Hi,\r\nAre we still on for lunch?\r\n")},
        {"uid": 2, "flags": set(),
         "data": msg("=?koi8-r?B?" + koi + "?= <ivan@example.ru>", "=?utf-8?Q?=D0=9E=D1=82=D1=87=D1=91=D1=82?= 49",
                     "QP soft=\r\nbreak and =C3=A9t=C3=A9",
                     "Content-Type: text/plain; charset=utf-8\r\nContent-Transfer-Encoding: quoted-printable\r\n")},
        {"uid": 3, "flags": set(), "data": msg("Shop <news@shop.example>", "HTML letter with a PDF", mixed,
                                               "MIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=B1\r\n")},
        {"uid": 4, "flags": set(), "data": cp1251},
    ],
    "Sent": [], "Trash": [],
}
next_uid = {"INBOX": 5, "Sent": 1, "Trash": 1}
lock = threading.Lock()


class IMAP(socketserver.StreamRequestHandler):
    def out(self, s):
        self.wfile.write(s.encode() if isinstance(s, str) else s)

    def handle(self):
        sel = "INBOX"
        self.out("* OK test IMAP ready\r\n")
        while True:
            line = self.rfile.readline()
            m = re.match(rb'(\S+) (\S+) ?(.*?)\r?\n', line)
            if not line:
                return
            if not m:
                continue
            tag, cmd, rest = m.group(1).decode(), m.group(2).decode().upper(), m.group(3).decode()
            if cmd == "UID":
                sub, _, rest = rest.partition(" ")
                cmd = "UID " + sub.upper()
            with lock:
                if self.command(tag, cmd, rest, sel) == "LOGOUT":
                    return
                if cmd == "SELECT":
                    sel = rest.strip('"')

    def command(self, tag, cmd, rest, sel):
        box = folders.get(sel, [])
        if cmd == "LOGIN":
            ok = re.findall(r'"((?:[^"\\]|\\.)*)"', rest) == [USER, PASS]
            self.out(tag + (" OK logged in\r\n" if ok else " NO wrong password\r\n"))
        elif cmd == "LIST":
            for k in folders:
                self.out('* LIST (\\HasNoChildren%s) "/" "%s"\r\n' % (" \\Sent" if k == "Sent" else "", k))
            self.out(tag + " OK\r\n")
        elif cmd == "SELECT":
            self.out("* %d EXISTS\r\n%s OK\r\n" % (len(folders[rest.strip('"')]), tag))
        elif cmd == "UID SEARCH":
            self.out("* SEARCH %s\r\n%s OK\r\n" % (" ".join(str(x["uid"]) for x in box), tag))
        elif cmd == "UID FETCH":
            rng, items = rest.split(" ", 1)
            lo, _, hi = rng.partition(":")
            lo, hi = int(lo), (1 << 30 if hi == "*" else int(hi or lo))
            for i, x in enumerate(box):
                if lo <= x["uid"] <= hi:
                    head = "* %d FETCH (UID %d FLAGS (%s)" % (i + 1, x["uid"], " ".join(sorted(x["flags"])))
                    if "BODY" in items:
                        self.out(head.encode() + b" BODY[] {%d}\r\n" % len(x["data"]) + x["data"] + b")\r\n")
                    else:
                        self.out(head + ")\r\n")
            self.out(tag + " OK\r\n")
        elif cmd == "UID STORE":
            uid, _, flags = rest.partition(" ")
            for x in box:
                if x["uid"] == int(uid):
                    x["flags"] |= set(re.findall(r'\\\w+', flags))
            self.out(tag + " OK\r\n")
        elif cmd == "EXPUNGE":
            box[:] = [x for x in box if "\\Deleted" not in x["flags"]]
            self.out(tag + " OK\r\n")
        elif cmd == "APPEND":
            m = re.match(r'"([^"]+)".*\{(\d+)\}', rest)
            self.out("+ go\r\n")
            data = self.rfile.read(int(m.group(2)))
            self.rfile.readline()
            name = m.group(1)
            folders[name].append({"uid": next_uid[name], "flags": {"\\Seen"}, "data": data})
            next_uid[name] += 1
            self.out(tag + " OK\r\n")
        elif cmd == "LOGOUT":
            self.out("* BYE\r\n%s OK\r\n" % tag)
            return "LOGOUT"
        else:
            self.out(tag + " BAD unknown\r\n")
        return None


class SMTP(socketserver.StreamRequestHandler):
    def out(self, s):
        self.wfile.write(s.encode())

    def handle(self):
        self.out("220 test SMTP\r\n")
        while True:
            line = self.rfile.readline()
            if not line:
                return
            c = line.decode(errors="replace").strip()
            u = c.upper()
            if u.startswith("EHLO"):
                self.out("250-test\r\n250 AUTH PLAIN\r\n")
            elif u.startswith("AUTH PLAIN"):
                ok = base64.b64decode(c.split()[2]).split(b"\0")[1:] == [USER.encode(), PASS.encode()]
                self.out("235 ok\r\n" if ok else "535 no\r\n")
            elif u == "DATA":
                self.out("354 go\r\n")
                data = b""
                while True:
                    l = self.rfile.readline()
                    if l in (b".\r\n", b".\n", b""):
                        break
                    data += l[1:] if l.startswith(b"..") else l
                with lock:
                    folders["INBOX"].append({"uid": next_uid["INBOX"], "flags": set(), "data": data})
                    next_uid["INBOX"] += 1
                self.out("250 queued\r\n")
            elif u == "QUIT":
                self.out("221 bye\r\n")
                return
            else:
                self.out("250 ok\r\n")


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


for port, handler in ((int(sys.argv[1]), IMAP), (int(sys.argv[2]), SMTP)):
    threading.Thread(target=Server(("127.0.0.1", port), handler).serve_forever, daemon=True).start()
while True:
    time.sleep(3600)
