#!/usr/bin/env python3
"""End-to-end host self-test for dmrd and http_stream chunked decoding.

Verifies all six Music Assistant / UPnP MediaRenderer defects:
  1) Strictly valid namespace-clean XML in description.xml and all three SCPDs
     (every relatedStateVariable exists in serviceStateTable, no unbound qq:).
  2) Legacy malformed UDN in dlna_uuid is replaced with a valid RFC 4122 v4
     UUID and persisted stably across restarts.
  3) http_stream_open/read decodes Transfer-Encoding: chunked and unknown-
     Content-Length streams byte-for-byte without corruption, ICY metadata
     inside the chunked body included (radio).
  4) UPnP HTTP port stays fixed across restarts.
  5) GetProtocolInfo advertises FLAC/MP3 (no raw L16).
  6) Truthful state machine: Play enters TRANSITIONING (not PLAYING) with
     RelTime=00:00:00; Pause succeeds (HTTP 200, no 501) in TRANSITIONING;
     control 'play' moves to PLAYING; control 'stop' on failure returns to
     STOPPED; GENA SUBSCRIBE/NOTIFY delivers LastChange XML.
"""

import http.client
import http.server
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import xml.etree.ElementTree as ET

UUID_RE = re.compile(
    r"^uuid:[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$"
)


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def soap_call(port, path, service, action, args_xml=""):
    body = (
        '<?xml version="1.0" encoding="utf-8"?>'
        '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
        's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
        f'<s:Body><u:{action} xmlns:u="{service}">{args_xml}</u:{action}></s:Body>'
        "</s:Envelope>"
    ).encode("utf-8")
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    conn.request(
        "POST",
        path,
        body=body,
        headers={
            "Content-Type": 'text/xml; charset="utf-8"',
            "SOAPACTION": f'"{service}#{action}"',
        },
    )
    resp = conn.getresponse()
    data = resp.read()
    conn.close()
    return resp.status, data


def send_control(sock_path, msg):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(2)
        s.connect(sock_path)
        s.sendall(msg.encode("utf-8") + b"\0")


def test_http_chunked(http_bin, tmpdir):
    payload = b"fLaC" + bytes((i * 37) & 0xFF for i in range(90000))

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/chunked.flac":
                self.send_response(200)
                self.send_header("Content-Type", "audio/flac")
                self.send_header("Transfer-Encoding", "chunked")
                self.send_header("Connection", "close")
                self.end_headers()
                pos = 0
                sizes = [7, 4096, 13, 16384, 512, 32768]
                idx = 0
                while pos < len(payload):
                    sz = min(sizes[idx % len(sizes)], len(payload) - pos)
                    ext = ";ext=1" if idx == 2 else ""
                    self.wfile.write(f"{sz:x}{ext}\r\n".encode("ascii"))
                    self.wfile.write(payload[pos : pos + sz])
                    self.wfile.write(b"\r\n")
                    pos += sz
                    idx += 1
                self.wfile.write(b"0\r\n\r\n")
            elif self.path == "/nolen.mp3":
                self.send_response(200)
                self.send_header("Content-Type", "audio/mpeg")
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(payload[:12345])

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        out1 = os.path.join(tmpdir, "chunked.out")
        res = subprocess.run(
            [http_bin, f"http://127.0.0.1:{port}/chunked.flac", out1],
            check=True,
            capture_output=True,
            text=True,
        )
        assert "chunked=1" in res.stdout and "content_length=0" in res.stdout, res.stdout
        with open(out1, "rb") as f:
            got = f.read()
        assert got == payload, f"chunked mismatch: {len(got)} vs {len(payload)}"

        out2 = os.path.join(tmpdir, "nolen.out")
        res = subprocess.run(
            [http_bin, f"http://127.0.0.1:{port}/nolen.mp3", out2],
            check=True,
            capture_output=True,
            text=True,
        )
        assert "chunked=0" in res.stdout and "content_length=0" in res.stdout, res.stdout
        with open(out2, "rb") as f:
            got2 = f.read()
        assert got2 == payload[:12345]
    finally:
        srv.shutdown()
        srv.server_close()


def icy_interleave(audio, metaint, blocks):
    """Returns `audio` with an ICY block after every `metaint` bytes, and the
    (start, end) of each block in the result. `blocks` is cycled through."""
    body, spans = bytearray(), []
    for n, pos in enumerate(range(0, len(audio), metaint)):
        piece = audio[pos : pos + metaint]
        body += piece
        if len(piece) == metaint:
            text = blocks[n % len(blocks)]
            units = (len(text) + 15) // 16
            start = len(body)
            body += bytes([units]) + text.ljust(units * 16, b"\0")
            spans.append((start, len(body)))
    return bytes(body), spans


def test_http_chunked_icy(http_bin, tmpdir):
    """Radio: chunked framing with ICY metadata inside the chunked body."""
    audio = bytes((i * 37 + (i >> 8)) & 0xFF for i in range(70001))
    title = "Guns N' Roses - Rock 'n' Roll; \u00e9"
    last = f"StreamTitle='{title}';StreamUrl='';".encode("utf-8")
    blocks = [b"StreamTitle='First';", b"", b"StreamTitle='" + b"x" * 200 + b"';" + b" " * 3800, last, b""]

    # Where the body is cut into chunks, given it and the spans of its blocks.
    plans = {
        "one-chunk": lambda body, spans: [],
        "bytewise": lambda body, spans: range(1, len(body)),
        "odd": lambda body, spans: range(1021, len(body), 1021),
        # Around every block: before the length byte, after it, inside the
        # payload (twice) and right after it.
        "straddle": lambda body, spans: [
            c for s, e in spans for c in (s, s + 1, s + 2, (s + e) // 2, e)
        ],
    }
    # The two from the field, and one small enough to put several blocks inside
    # the 8 KB read that also carries the headers.
    metaints = (16000, 16384, 500)

    paths = {}
    for metaint in metaints:
        # Stop where the block just sent is `last`, plus a tail of audio.
        intervals = len(audio) // metaint
        intervals -= (intervals - 4) % len(blocks)
        want = audio[: intervals * metaint + 321]
        body, spans = icy_interleave(want, metaint, blocks)
        for name, plan in plans.items():
            cuts = sorted({c for c in plan(body, spans) if 0 < c < len(body)})
            chunks = [body[a:b] for a, b in zip([0] + cuts, cuts + [len(body)])]
            wire = b"".join(b"%x\r\n%s\r\n" % (len(c), c) for c in chunks) + b"0\r\n\r\n"
            paths[f"/{metaint}/{name}"] = (metaint, wire, want, True)

    # Broken framing, which must end in an error and with no audio past it.
    cut = icy_interleave(audio[:501], 500, blocks)[0][:510]
    tail = audio[:16] + b"\r\n0\r\n\r\n"
    paths["/cut-in-metadata"] = (500, b"%x\r\n%s\r\n0\r\n\r\n" % (len(cut), cut), audio[:500], False)
    paths["/size-trailing-junk"] = (500, b"10zz\r\n" + tail, b"", False)
    paths["/size-prefix"] = (500, b"0x10\r\n" + tail, b"", False)
    paths["/size-overflow"] = (500, b"f" * 17 + b"\r\n" + tail, b"", False)
    paths["/chunk-too-long"] = (500, b"f\r\n" + tail, audio[:15], False)

    seen_encodings = set()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        wbufsize = 1 << 20  # headers and first body bytes leave in one segment

        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            seen_encodings.add(self.headers.get("Accept-Encoding"))
            if self.path == "/moved":
                self.send_response(302)
                self.send_header("Location", f"//127.0.0.1:{port}/16000/odd")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            if self.path not in paths:
                self.send_error(404)
                return
            metaint, wire, _, _ = paths[self.path]
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("icy-name", "Test FM")
            self.send_header("icy-metaint", str(metaint))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(wire)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    out = os.path.join(tmpdir, "icy.out")

    def fetch(path):
        return subprocess.run(
            [http_bin, f"http://127.0.0.1:{port}{path}", out], capture_output=True, text=True, timeout=30
        )

    try:
        for path, (metaint, _, want, ok) in paths.items():
            res = fetch(path)
            with open(out, "rb") as f:
                got = f.read()
            assert got == want, f"{path}: audio mismatch: {len(got)} vs {len(want)}; {res}"
            if not ok:
                assert res.returncode != 0 and "returned error" in res.stderr, (path, res)
                continue
            assert res.returncode == 0, (path, res)
            lines = res.stdout.splitlines()
            assert "chunked=1" in lines[0], (path, lines)
            assert f"icy_metaint={metaint}" in lines, (path, lines)
            assert f"stream_title={title}" in lines, (path, lines)

        # A redirect that names a host but no scheme.
        res = fetch("/moved")
        assert res.returncode == 0 and f"stream_title={title}" in res.stdout.splitlines(), res

        # A station that says no leaves a line in the log.
        res = fetch("/missing")
        assert res.returncode != 0 and "http: stream 127.0.0.1/missing -> status 404" in res.stderr, res

        assert seen_encodings == {"identity"}, seen_encodings
    finally:
        srv.shutdown()
        srv.server_close()


def test_dmrd(dmrd_bin, tmpdir):
    streamer_sock = os.path.join(tmpdir, "dmr_streamer")
    control_sock = os.path.join(tmpdir, "dmr_control")
    uuid_path = os.path.join(tmpdir, "dlna_uuid")
    result_path = os.path.join(tmpdir, "dlna_result.txt")
    port = free_port()

    # Seed legacy malformed HiBy UUID to verify automatic migration.
    with open(uuid_path, "w") as f:
        f.write("HiByMusic-e8583cc5-ecb5-4364-a\n")

    # Mock sonix-player /data/dmr_streamer UNIX server.
    streamer_msgs = []
    pos_reply = ["42@180"]
    stop_evt = threading.Event()
    usock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    usock.bind(streamer_sock)
    usock.listen(16)
    usock.settimeout(0.2)

    def streamer_loop():
        while not stop_evt.is_set():
            try:
                c, _ = usock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            data = c.recv(4096).split(b"\0", 1)[0].decode("utf-8", errors="replace")
            streamer_msgs.append(data)
            if data == "get_position_info":
                c.sendall(pos_reply[0].encode("utf-8") + b"\0")
            elif data == "get_volume":
                c.sendall(b"65\0")
            c.close()

    st_thread = threading.Thread(target=streamer_loop, daemon=True)
    st_thread.start()

    # Local GENA callback receiver.
    gena_events = []

    class GenaHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_NOTIFY(self):
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n)
            ET.fromstring(body)  # Must be strictly valid XML
            gena_events.append((self.headers.get("SEQ"), body.decode("utf-8")))
            self.send_response(200)
            self.end_headers()

    gena_srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), GenaHandler)
    gena_port = gena_srv.server_address[1]
    gt = threading.Thread(target=gena_srv.serve_forever, daemon=True)
    gt.start()

    env = os.environ.copy()
    env.update(
        {
            "DMRD_STREAMER_SOCKET": streamer_sock,
            "DMRD_CONTROL_SOCKET": control_sock,
            "DMRD_UUID_PATH": uuid_path,
            "DMRD_RESULT_PATH": result_path,
            "DMRD_PORT": str(port),
            "DMRD_NO_SSDP": "1",
        }
    )

    def start_dmrd():
        if os.path.exists(result_path):
            os.remove(result_path)
        p = subprocess.Popen([dmrd_bin, "-f", "TempoTec V3 Blaze & Test"], env=env)
        for _ in range(50):
            if os.path.exists(result_path):
                with open(result_path) as f:
                    if "dlna_success_init" in f.read():
                        return p
            time.sleep(0.05)
        p.kill()
        raise AssertionError("dmrd did not write dlna_success_init")

    proc = start_dmrd()
    try:
        # 1) Strict XML validation of description.xml + all 3 SCPDs.
        desc_bytes = urllib.request.urlopen(f"http://127.0.0.1:{port}/description.xml", timeout=3).read()
        root = ET.fromstring(desc_bytes)
        ns = {"d": "urn:schemas-upnp-org:device-1-0"}
        udn = root.findtext(".//d:UDN", namespaces=ns)
        assert udn and UUID_RE.match(udn), f"invalid UDN: {udn}"
        fname = root.findtext(".//d:friendlyName", namespaces=ns)
        assert fname == "TempoTec V3 Blaze & Test", fname

        for svc in root.findall(".//d:service", namespaces=ns):
            scpd_url = svc.findtext("d:SCPDURL", namespaces=ns)
            scpd_bytes = urllib.request.urlopen(f"http://127.0.0.1:{port}{scpd_url}", timeout=3).read()
            scpd = ET.fromstring(scpd_bytes)
            sns = {"s": "urn:schemas-upnp-org:service-1-0"}
            vars_defined = {v.findtext("s:name", namespaces=sns) for v in scpd.findall(".//s:stateVariable", namespaces=sns)}
            for arg in scpd.findall(".//s:argument", namespaces=sns):
                rv = arg.findtext("s:relatedStateVariable", namespaces=sns)
                assert rv in vars_defined, f"{scpd_url}: missing stateVariable {rv}"

        # 2) ProtocolInfo check: FLAC/MP3 present, no raw audio/L16.
        cm_svc = "urn:schemas-upnp-org:service:ConnectionManager:1"
        st, body = soap_call(port, "/upnp/control/connectionmanager", cm_svc, "GetProtocolInfo")
        assert st == 200
        sink = ET.fromstring(body).findtext(".//Sink")
        assert "audio/flac" in sink and "audio/mpeg" in sink and "audio/L16" not in sink, sink

        # 3) GENA SUBSCRIBE -> initial SEQ 0 NOTIFY.
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        conn.request(
            "SUBSCRIBE",
            "/upnp/event/avtransport",
            headers={
                "CALLBACK": f"<http://127.0.0.1:{gena_port}/cb>",
                "NT": "upnp:event",
                "TIMEOUT": "Second-1800",
            },
        )
        resp = conn.getresponse()
        sid = resp.getheader("SID")
        resp.read()
        conn.close()
        assert resp.status == 200 and sid and sid.startswith("uuid:")
        for _ in range(30):
            if gena_events:
                break
            time.sleep(0.05)
        assert gena_events and gena_events[0][0] == "0", gena_events

        # 4) SetAVTransportURI + Play -> TRANSITIONING (not PLAYING!), RelTime 00:00:00.
        avt_svc = "urn:schemas-upnp-org:service:AVTransport:1"
        didl = (
            "&lt;DIDL-Lite&gt;&lt;item&gt;&lt;dc:title&gt;Test &amp; Song&lt;/dc:title&gt;"
            "&lt;upnp:artist&gt;Artist&lt;/upnp:artist&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;"
        )
        st, _ = soap_call(
            port,
            "/upnp/control/avtransport",
            avt_svc,
            "SetAVTransportURI",
            f"<InstanceID>0</InstanceID><CurrentURI>http://127.0.0.1:8095/stream.flac?a=1&amp;b=2</CurrentURI>"
            f"<CurrentURIMetaData>{didl}</CurrentURIMetaData>",
        )
        assert st == 200
        for _ in range(20):
            if "set_meta:title:Test & Song" in streamer_msgs:
                break
            time.sleep(0.02)
        assert "set_uri:http://127.0.0.1:8095/stream.flac?a=1&b=2" in streamer_msgs
        assert "set_meta:title:Test & Song" in streamer_msgs

        st, _ = soap_call(port, "/upnp/control/avtransport", avt_svc, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>")
        assert st == 200

        st, body = soap_call(port, "/upnp/control/avtransport", avt_svc, "GetTransportInfo", "<InstanceID>0</InstanceID>")
        assert st == 200
        assert ET.fromstring(body).findtext(".//CurrentTransportState") == "TRANSITIONING"

        st, body = soap_call(port, "/upnp/control/avtransport", avt_svc, "GetPositionInfo", "<InstanceID>0</InstanceID>")
        assert st == 200
        assert ET.fromstring(body).findtext(".//RelTime") == "00:00:00"

        # 5) Pause while TRANSITIONING must return 200 OK (no 501).
        st, _ = soap_call(port, "/upnp/control/avtransport", avt_svc, "Pause", "<InstanceID>0</InstanceID>")
        assert st == 200
        st, body = soap_call(port, "/upnp/control/avtransport", avt_svc, "GetTransportInfo", "<InstanceID>0</InstanceID>")
        assert ET.fromstring(body).findtext(".//CurrentTransportState") == "PAUSED_PLAYBACK"

        # 6) Player confirms playback -> PLAYING + truthful RelTime.
        send_control(control_sock, "play")
        time.sleep(0.1)
        st, body = soap_call(port, "/upnp/control/avtransport", avt_svc, "GetTransportInfo", "<InstanceID>0</InstanceID>")
        assert ET.fromstring(body).findtext(".//CurrentTransportState") == "PLAYING"
        st, body = soap_call(port, "/upnp/control/avtransport", avt_svc, "GetPositionInfo", "<InstanceID>0</InstanceID>")
        pos_xml = ET.fromstring(body)
        assert pos_xml.findtext(".//RelTime") == "00:00:42"
        assert pos_xml.findtext(".//TrackDuration") == "00:03:00"

        # 7) New track fails to decode -> player sends 'stop' -> STOPPED (no phantom PLAYING).
        st, _ = soap_call(
            port,
            "/upnp/control/avtransport",
            avt_svc,
            "SetAVTransportURI",
            "<InstanceID>0</InstanceID><CurrentURI>http://127.0.0.1:8095/bad.flac</CurrentURI><CurrentURIMetaData></CurrentURIMetaData>",
        )
        assert st == 200
        st, _ = soap_call(port, "/upnp/control/avtransport", avt_svc, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>")
        assert st == 200
        send_control(control_sock, "stop")
        time.sleep(0.1)
        st, body = soap_call(port, "/upnp/control/avtransport", avt_svc, "GetTransportInfo", "<InstanceID>0</InstanceID>")
        assert ET.fromstring(body).findtext(".//CurrentTransportState") == "STOPPED"

        # 7b) RenderingControl SUBSCRIBE must report real device volume (65, not 50),
        #     and local volume changes via control 'set_volume@N' emit a GENA event.
        rcs_before = len(gena_events)
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        conn.request(
            "SUBSCRIBE",
            "/upnp/event/renderingcontrol",
            headers={
                "CALLBACK": f"<http://127.0.0.1:{gena_port}/rcs>",
                "NT": "upnp:event",
                "TIMEOUT": "Second-1800",
            },
        )
        resp = conn.getresponse()
        resp.read()
        conn.close()
        assert resp.status == 200
        for _ in range(30):
            if len(gena_events) > rcs_before:
                break
            time.sleep(0.05)
        assert len(gena_events) > rcs_before and 'val=&quot;65&quot;' in gena_events[rcs_before][1], gena_events[rcs_before:]

        rcs_before = len(gena_events)
        send_control(control_sock, "set_volume@23")
        for _ in range(30):
            if len(gena_events) > rcs_before:
                break
            time.sleep(0.05)
        assert any('val=&quot;23&quot;' in ev[1] for ev in gena_events[rcs_before:]), gena_events[rcs_before:]

        # 7c) SetNextAVTransportURI + player 'next' advances to the queued track.
        st, _ = soap_call(
            port,
            "/upnp/control/avtransport",
            avt_svc,
            "SetNextAVTransportURI",
            "<InstanceID>0</InstanceID><NextURI>http://127.0.0.1:8095/next.flac</NextURI><NextURIMetaData></NextURIMetaData>",
        )
        assert st == 200
        send_control(control_sock, "next")
        for _ in range(20):
            if "set_uri:http://127.0.0.1:8095/next.flac" in streamer_msgs:
                break
            time.sleep(0.02)
        assert "set_uri:http://127.0.0.1:8095/next.flac" in streamer_msgs
        st, body = soap_call(port, "/upnp/control/avtransport", avt_svc, "GetTransportInfo", "<InstanceID>0</InstanceID>")
        assert ET.fromstring(body).findtext(".//CurrentTransportState") == "TRANSITIONING"

        # 8) Clean shutdown via control 'exit', then restart on exact same port & same UUID.
        send_control(control_sock, "exit")
        assert proc.wait(timeout=5) == 0

        proc = start_dmrd()
        desc2 = urllib.request.urlopen(f"http://127.0.0.1:{port}/description.xml", timeout=3).read()
        udn2 = ET.fromstring(desc2).findtext(".//d:UDN", namespaces=ns)
        assert udn2 == udn, f"UUID drifted across restart: {udn} -> {udn2}"
        send_control(control_sock, "exit")
        assert proc.wait(timeout=5) == 0
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        stop_evt.set()
        usock.close()
        gena_srv.shutdown()
        gena_srv.server_close()


def main():
    if len(sys.argv) != 3:
        sys.exit(f"usage: {sys.argv[0]} <dmrd_host_bin> <http_stream_selftest_bin>")
    dmrd_bin, http_bin = sys.argv[1], sys.argv[2]
    with tempfile.TemporaryDirectory(prefix="dlna-selftest-") as tmpdir:
        test_http_chunked(http_bin, tmpdir)
        test_http_chunked_icy(http_bin, tmpdir)
        test_dmrd(dmrd_bin, tmpdir)
    print("dlna_selftest: all checks passed")


if __name__ == "__main__":
    main()
