# SPDX-License-Identifier: GPL-2.0-only
"""Run the Linux daemon with a fake on-hook FXS and local SIP peers."""

from contextlib import ExitStack
from pathlib import Path
import json
import socket
import subprocess
import sys
import tempfile
import time


def bind(stack):
    sock = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
    sock.bind(("127.0.0.1", 0))
    sock.settimeout(4)
    return sock


def reply(sock, code, extra=""):
    data, src = sock.recvfrom(8192)
    msg = data.decode("ascii")
    assert msg.startswith("REGISTER sip:ims.example SIP/2.0\r\n")
    assert "User-Agent: TestPhone/2.0\r\n" in msg
    fields = [s for s in msg.split("\r\n") if s.startswith(
        ("Via:", "To:", "From:", "Call-ID:", "CSeq:", "Contact:"))]
    packet = f"SIP/2.0 {code} Status\r\n" + "\r\n".join(fields)
    sock.sendto((packet + "\r\n" + extra + "Content-Length: 0\r\n\r\n").encode(), src)
    return msg, src


def check_incoming(caller, dest, work, status, call_id, private=False):
    def send(method):
        body = "v=0\r\nc=IN IP4 192.0.2.20\r\nm=audio 4000 RTP/AVP 8\r\n" if method == "INVITE" else ""
        privacy = "Privacy: id\r\n" if private else ""
        msg = (f"{method} sip:1001@ims.example SIP/2.0\r\n"
               f"Via: SIP/2.0/UDP 127.0.0.1:{caller.getsockname()[1]};branch=z9hG4bK{call_id}\r\n"
               "From: <tel:55551000;phone-context=+86>;tag=phone\r\n"
               "To: <sip:1001@ims.example>\r\n"
               "P-Asserted-Identity: <tel:02155550123;phone-context=+86>,"
               "<sip:+862155550123@ims.example>\r\n"
               f"{privacy}Call-ID: {call_id}\r\nCSeq: 2 {method}\r\n"
               "Contact: <sip:caller@ims.example>\r\nContent-Type: application/sdp\r\n"
               f"Content-Length: {len(body)}\r\n\r\n{body}")
        caller.sendto(msg.encode(), dest)

    def wait_state(state):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            live = json.loads(status.read_text())
            if live["call_state"] == state:
                return live
            time.sleep(0.02)
        raise AssertionError(live["call_state"])

    send("INVITE")
    assert caller.recv(8192).startswith(b"SIP/2.0 180 ")
    assert wait_state("ringing")["caller_id"] == ("" if private else "02155550123")
    cid = work / "ring_cid"
    if private or not cid.exists():
        assert (work / "ring").read_text() == "1"
        assert not cid.exists() or not cid.read_text()
    else:
        fmt, stamp, digits = cid.read_text().split()
        assert fmt == "sdmf" and len(stamp) == 8 and stamp.isdigit()
        assert digits == "02155550123"
        cid.write_text("")
        send("INVITE")
        assert caller.recv(8192).startswith(b"SIP/2.0 180 ")
    send("CANCEL")
    assert caller.recv(8192).startswith(b"SIP/2.0 200 ")
    assert caller.recv(8192).startswith(b"SIP/2.0 487 ")
    assert wait_state("idle")["caller_id"] == ""
    assert (work / "ring").read_text() == "0"
    assert not cid.exists() or not cid.read_text()


def main(exe):
    with ExitStack() as stack:
        work = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        primary, backup, caller = [bind(stack) for _ in range(3)]
        local, rtp = bind(stack), bind(stack)
        config = work / "sip.conf"
        config.write_text(f"""local_ip=127.0.0.1
local_port={local.getsockname()[1]}
rtp_port={rtp.getsockname()[1]}
server=127.0.0.1
server_port={primary.getsockname()[1]}
backup_server=127.0.0.1
backup_server_port={backup.getsockname()[1]}
strict_port=0
domain=ims.example
username=1001
auth_username=1001@ims.example
password=example
user_agent=TestPhone/2.0
telephone_event_pt=103
immediate=201|209|220
max_digits=14
""")
        for attr in ("hook", "ring", "tone", "state", "auto_mode", "highpass", "ac_profile"):
            (work / attr).write_text("0")
        status = work / "status.json"
        local.close()
        rtp.close()
        proc = subprocess.Popen([exe, "-C", config, "-J", status, "-K", work / "lock",
                                 "-D", "/dev/null", "-S", work])
        try:
            reply(primary, 503)
            reply(backup, 401, 'WWW-Authenticate: Digest realm="ims.example", '
                                'nonce="test", opaque="", qop="auth"\r\n')
            msg, dest = reply(backup, 200, "Expires: 1800\r\n")
            assert "Authorization: Digest " in msg and 'opaque=""' in msg
            # A different source port on an explicitly trusted IP must
            # get its own response instead of sending it to the registrar.
            request = ("OPTIONS sip:1001@ims.example SIP/2.0\r\n"
                       f"Via: SIP/2.0/UDP 127.0.0.1:{caller.getsockname()[1]};branch=z9hG4bK999\r\n"
                       "From: <sip:test@ims.example>;tag=phone\r\n"
                       "To: <sip:1001@ims.example>\r\nCall-ID: test\r\n"
                       "CSeq: 1 OPTIONS\r\nContent-Length: 0\r\n\r\n\r\n")
            caller.sendto(request.encode(), dest)
            packet, addr = caller.recvfrom(8192)
            assert addr == dest and packet.startswith(b"SIP/2.0 200 OK")
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline:
                if status.exists() and json.loads(status.read_text())["registered"]:
                    break
                time.sleep(0.05)
            live = json.loads(status.read_text())
            assert live["registered"] and live["active_port"] == backup.getsockname()[1]
            assert "password" not in live
            check_incoming(caller, dest, work, status, "legacy")
            (work / "ring_cid").write_text("")
            check_incoming(caller, dest, work, status, "display")
            check_incoming(caller, dest, work, status, "hidden", private=True)
        finally:
            proc.terminate()
            proc.wait(timeout=4)
        assert proc.returncode == 0
        assert (work / "auto_mode").read_text().startswith("1")
        print("SIP UDP failover, reply routing and caller ID passed")


if __name__ == "__main__":
    main(sys.argv[1])
