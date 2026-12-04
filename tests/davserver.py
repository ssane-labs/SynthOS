"""A small CalDAV server for the calendar tests in tests/run.sh: one calendar at /cal/ for user test, password
secret; REPORT lists every event with its ETag and data, PUT and DELETE change them. usage: davserver.py PORT"""
import base64
import hashlib
import http.server
import sys
from xml.sax.saxutils import escape

AUTH = "Basic " + base64.b64encode(b"test:secret").decode()


def ics(uid, lines):
    return ("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//test//EN\r\nBEGIN:VEVENT\r\nUID:%s\r\n%s\r\n"
            "END:VEVENT\r\nEND:VCALENDAR\r\n" % (uid, "\r\n".join(lines))).encode()


events = {
    "standup.ics": ics("standup", ["DTSTART;TZID=Europe/Berlin:20300107T093000", "DTEND;TZID=Europe/Berlin:"
                                   "20300107T094500", "SUMMARY:Team standup", "RRULE:FREQ=WEEKLY;COUNT=3"]),
    "holiday.ics": ics("holiday", ["DTSTART;VALUE=DATE:20300101", "DTEND;VALUE=DATE:20300102",
                                   "SUMMARY:New Year\\, at home"]),
    "review.ics": ics("review", ["DTSTART:20300110T130000Z", "DURATION:PT1H30M", "SUMMARY:Design review",
                                 "LOCATION:Room 4"]),
}


def etag(data):
    return '"%s"' % hashlib.sha1(data).hexdigest()[:12]


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, code, body=b"", ctype="application/xml; charset=utf-8", extra=None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def allowed(self):
        if self.headers.get("Authorization") == AUTH and self.path.startswith("/cal/"):
            return True
        self.reply(401, b"", "text/plain", {"WWW-Authenticate": 'Basic realm="cal"'})
        return False

    def body(self):
        return self.rfile.read(int(self.headers.get("Content-Length") or 0))

    def do_REPORT(self):
        self.body()
        if not self.allowed():
            return
        parts = ['<?xml version="1.0"?><d:multistatus xmlns:d="DAV:" xmlns:cal="urn:ietf:params:xml:ns:caldav">']
        for name, data in sorted(events.items()):
            parts.append("<d:response><d:href>/cal/%s</d:href><d:propstat><d:prop><d:getetag>%s</d:getetag>"
                         "<cal:calendar-data>%s</cal:calendar-data></d:prop><d:status>HTTP/1.1 200 OK</d:status>"
                         "</d:propstat></d:response>" % (name, escape(etag(data)), escape(data.decode())))
        parts.append("</d:multistatus>")
        self.reply(207, "".join(parts).encode())

    def do_PUT(self):
        data = self.body()
        if not self.allowed():
            return
        events[self.path[5:]] = data
        self.reply(201, b"", "text/plain", {"ETag": etag(data)})

    def do_DELETE(self):
        if not self.allowed():
            return
        self.reply(204 if events.pop(self.path[5:], None) else 404, b"", "text/plain")


http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), Handler).serve_forever()
