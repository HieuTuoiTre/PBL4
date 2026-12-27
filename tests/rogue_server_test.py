import os
import socket
import struct
import threading
import time

HOST = "0.0.0.0"
AUTH_PORT = 8080
RFB_PORT = 5900
AUDIO_PORT = 8082

# From Shared/Protocol.h
MSG_AUTH_REQUEST = 22
MSG_AUTH_RESPONSE = 23
MSG_AUTH_CHALLENGE = 33
AUTH_SUCCESS = 0

HEADER_FMT = "<BI"             # 1-byte type + 4-byte uint32 size (5 bytes)
AUTH_RESP_FMT = "<B64s16s32s"  # status + message + serverChallenge + serverProof (113 bytes)

rfb_hits = 0
audio_hits = 0


def recv_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def send_packet(conn, msg_type, payload):
    header = struct.pack(HEADER_FMT, msg_type, len(payload))
    conn.sendall(header + payload)


def watch_port(port, label):
    global rfb_hits, audio_hits
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((HOST, port))
    s.listen(5)
    print(f"[WATCH] Listening on {HOST}:{port} ({label})")
    while True:
        conn, addr = s.accept()
        if port == RFB_PORT:
            rfb_hits += 1
        elif port == AUDIO_PORT:
            audio_hits += 1
        print(f"[FAIL] Unexpected connection to {label} ({port}) from {addr}")
        conn.close()


def run_rogue_auth():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((HOST, AUTH_PORT))
    s.listen(1)
    print(f"[ROGUE] Waiting for Manager on {HOST}:{AUTH_PORT}...")

    conn, addr = s.accept()
    print(f"[ROGUE] Manager connected from {addr}")

    try:
        # 1) Send MSG_AUTH_CHALLENGE (16-byte random serverChallenge)
        server_challenge = os.urandom(16)
        send_packet(conn, MSG_AUTH_CHALLENGE, server_challenge)
        print(f"[ROGUE] Sent MSG_AUTH_CHALLENGE ({len(server_challenge)} bytes)")

        # 2) Read MSG_AUTH_REQUEST header (5 bytes) + payload (84 bytes)
        hdr_bytes = recv_exact(conn, 5)
        if not hdr_bytes:
            print("[FAIL] Manager closed before sending MSG_AUTH_REQUEST")
            return
        msg_type, payload_size = struct.unpack(HEADER_FMT, hdr_bytes)
        req_payload = recv_exact(conn, payload_size)
        print(f"[ROGUE] Received type={msg_type}, size={payload_size} bytes")

        if msg_type != MSG_AUTH_REQUEST or payload_size != 84:
            print("[WARN] Unexpected request type/size — check endianness or protocol version.")

        # 3) Send MSG_AUTH_RESPONSE with AUTH_SUCCESS=0 and invalid serverProof
        message = b"Authenticated successfully"  # auto zero-padded to 64 bytes by 64s
        bad_server_proof = b"\x00" * 32        # deliberately invalid 32-byte HMAC proof

        resp_payload = struct.pack(
            AUTH_RESP_FMT,
            AUTH_SUCCESS,
            message,
            server_challenge,  # echoed accurately so serverChallengeOk == true
            bad_server_proof,  # invalid so serverProofOk == false
        )
        assert len(resp_payload) == 113
        send_packet(conn, MSG_AUTH_RESPONSE, resp_payload)
        print("[ROGUE] Sent MSG_AUTH_RESPONSE (status=AUTH_SUCCESS, invalid serverProof)")

        # 4) Confirm Manager closes the connection
        conn.settimeout(5.0)
        try:
            extra = conn.recv(1024)
            if not extra:
                print("[PASS] Manager closed socket cleanly after invalid serverProof.")
            else:
                print(f"[CHECK] Manager sent extra data ({len(extra)} bytes): {extra!r}")
        except (ConnectionResetError, ConnectionAbortedError):
            print("[PASS] Manager reset connection after invalid serverProof.")
        except socket.timeout:
            print("[FAIL] Manager kept connection open past 5s.")
    finally:
        conn.close()
        time.sleep(2)
        print(f"[SUMMARY] RFB ({RFB_PORT}) connections: {rfb_hits} | Audio ({AUDIO_PORT}) connections: {audio_hits}")
        s.close()


threading.Thread(target=watch_port, args=(RFB_PORT, "RFB"), daemon=True).start()
threading.Thread(target=watch_port, args=(AUDIO_PORT, "Audio"), daemon=True).start()
run_rogue_auth()
