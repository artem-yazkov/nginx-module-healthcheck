#!/usr/bin/env python3
"""
Single-threaded mock server with multiplexing (selectors).
Protocol logic lives in TCPProtocol / TLSProtocol / HTTPProtocol /
HTTPSProtocol / GRPCProtocol / GRPCSProtocol.
"""

import json
import sys
import os
import socket
import ssl
import selectors
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import urlparse, parse_qs
import datetime


# ---------- Protocol handlers ----------

class TCPProtocol:
    """Base connection handler for cleartext TCP."""

    protocol_name = "tcp"
    needs_tls = False
    defer_close = False

    def __init__(self, sock, addr, server_port, response_body,
                 response_code=None, response_headers=None, ssl_context=None,
                 serving_status=1, protocol=None, routes=None):
        self.sock = sock
        self.addr = addr
        self.server_port = server_port
        self.protocol = protocol or self.protocol_name
        self.response_body = response_body
        self.response_code = response_code
        self.response_headers_raw = response_headers or {}
        self.ssl_context = ssl_context
        self.serving_status = int(serving_status) if serving_status is not None else 1
        # Optional path -> {response_code, response_body, response_headers}
        self.routes = routes or {}
        self.handshake_done = not self.needs_tls
        self.read_buffer = b""
        self.write_buffer = b""
        self.request_ready = False
        self.request_complete = False
        self.http_request = None
        self.send_on_accept = False
        self.persist = False
        self.requests_on_conn = 0

    def queue_banner(self):
        """Unsolicited response after accept (TCP expect-first health checks)."""
        port = self.server_port
        try:
            bump_request_count(port)
        except NameError:
            pass
        body = TCPProtocol.substitute_placeholders(self.response_body or "", port)
        self.write_buffer = body.encode("utf-8")
        self.request_complete = True
        TCPProtocol.log_request(
            protocol=self.protocol,
            client_addr=self.addr[0],
            client_port=self.addr[1],
            server_port=port,
            request_data="",
            response_data=body,
        )

    @staticmethod
    def substitute_placeholders(text, port):
        if isinstance(text, str):
            return text.replace("{port}", str(port))
        if isinstance(text, dict):
            return {k: TCPProtocol.substitute_placeholders(v, port) for k, v in text.items()}
        if isinstance(text, list):
            return [TCPProtocol.substitute_placeholders(i, port) for i in text]
        return text

    @staticmethod
    def log_request(protocol, client_addr, client_port, server_port,
                    request_data, response_data, response_code=None,
                    request_headers=None, response_headers=None,
                    method=None, path=None, query_params=None):
        print(f"[+] {protocol.upper()} request from {client_addr}:{client_port} -> server port {server_port}")
        if method:
            print(f"        Method: {method}")
        if path:
            print(f"        URL path: {path}")
        if query_params:
            print(f"        Query parameters: {query_params}")
        print(f"        Request headers: {request_headers if request_headers else '-'}")
        print(f"        Request body: {request_data if request_data else '-'}")
        if response_code is not None:
            print(f"        Response code: {response_code}")
        if response_headers:
            print(f"        Response headers: {response_headers}")
        print(f"        Response body: {response_data}")

    def close_connection(self):
        try:
            self.sock.close()
        except Exception:
            pass

    def do_handshake(self):
        self.handshake_done = True
        return True

    def _connection_mode(self):
        cfg = PORT_CONFIGS.get(self.server_port) or {}
        mode = str(cfg.get("connection") or "close").lower()
        return "keep-alive" if mode in ("keep-alive", "keepalive") else "close"

    def _close_after_requests(self):
        cfg = PORT_CONFIGS.get(self.server_port) or {}
        try:
            n = int(cfg.get("close_after_requests") or 0)
        except (TypeError, ValueError):
            n = 0
        return n if n > 0 else 0

    def feed_data(self, data):
        if not self.handshake_done:
            return
        self.read_buffer += data
        self._handle_data()

    def _handle_data(self):
        request_body = self.read_buffer.decode("utf-8", errors="replace")
        port = self.server_port
        try:
            bump_request_count(port)
        except NameError:
            pass
        substituted_body = TCPProtocol.substitute_placeholders(self.response_body, port)
        self.write_buffer = substituted_body.encode("utf-8")
        TCPProtocol.log_request(
            protocol=self.protocol,
            client_addr=self.addr[0],
            client_port=self.addr[1],
            server_port=self.server_port,
            request_data=request_body,
            response_data=substituted_body,
        )
        self.request_complete = True

class TLSProtocol(TCPProtocol):
    """TCP with TLS handshake; owns certificate and SSL context helpers."""

    protocol_name = "tls"
    needs_tls = True

    @staticmethod
    def generate_self_signed_cert_crypto(certfile, keyfile):
        """Generate self-signed certificate using cryptography library."""
        try:
            from cryptography import x509
            from cryptography.x509.oid import NameOID
            from cryptography.hazmat.primitives import hashes, serialization
            from cryptography.hazmat.primitives.asymmetric import rsa
            import datetime as _dt

            private_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
            subject = issuer = x509.Name([
                x509.NameAttribute(NameOID.COUNTRY_NAME, "RU"),
                x509.NameAttribute(NameOID.STATE_OR_PROVINCE_NAME, "Moscow"),
                x509.NameAttribute(NameOID.LOCALITY_NAME, "Moscow"),
                x509.NameAttribute(NameOID.ORGANIZATION_NAME, "MockServer"),
                x509.NameAttribute(NameOID.COMMON_NAME, "localhost"),
            ])
            cert = (
                x509.CertificateBuilder()
                .subject_name(subject)
                .issuer_name(issuer)
                .public_key(private_key.public_key())
                .serial_number(x509.random_serial_number())
                .not_valid_before(_dt.datetime.utcnow())
                .not_valid_after(_dt.datetime.utcnow() + _dt.timedelta(days=365))
                .add_extension(x509.SubjectAlternativeName([x509.DNSName("localhost")]), critical=False)
                .sign(private_key, hashes.SHA256())
            )
            with open(keyfile, "wb") as f:
                f.write(private_key.private_bytes(
                    encoding=serialization.Encoding.PEM,
                    format=serialization.PrivateFormat.PKCS8,
                    encryption_algorithm=serialization.NoEncryption(),
                ))
            with open(certfile, "wb") as f:
                f.write(cert.public_bytes(serialization.Encoding.PEM))
            print(f"[*] Generated certificate via cryptography: {certfile}, {keyfile}")
            return True
        except Exception as e:
            print(f"[!] Cryptography certificate generation failed: {e}")
            return False

    @staticmethod
    def generate_self_signed_cert_openssl(certfile, keyfile):
        """Generate self-signed certificate using openssl command line."""
        try:
            cmd = (
                f"openssl req -x509 -newkey rsa:2048 -nodes -keyout {keyfile} "
                f"-out {certfile} -days 365 -subj '/CN=localhost'"
            )
            ret = os.system(cmd)
            if ret == 0:
                print(f"[*] Generated certificate via openssl: {certfile}, {keyfile}")
                return True
            print(f"[!] OpenSSL command failed with exit code {ret}")
            return False
        except Exception as e:
            print(f"[!] OpenSSL certificate generation failed: {e}")
            return False

    @staticmethod
    def create_ssl_context(certfile="server.crt", keyfile="server.key", alpn=None):
        """Create SSL context; auto-generate certs if missing. alpn e.g. ["h2"] or ["http/1.1"]."""
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        if not (os.path.exists(certfile) and os.path.exists(keyfile)):
            generated = TLSProtocol.generate_self_signed_cert_crypto(certfile, keyfile)
            if not generated:
                generated = TLSProtocol.generate_self_signed_cert_openssl(certfile, keyfile)
            if not generated:
                raise RuntimeError(
                    f"Failed to generate certificate. Provide {certfile}/{keyfile} "
                    f"or install cryptography/openssl."
                )
        context.load_cert_chain(certfile, keyfile)
        if alpn:
            try:
                context.set_alpn_protocols(list(alpn))
            except Exception:
                pass
        return context

    def close_connection(self):
        if self.handshake_done:
            try:
                self.sock.unwrap()
            except Exception:
                pass
        try:
            self.sock.close()
        except Exception:
            pass

    def do_handshake(self):
        try:
            self.sock.do_handshake()
            if not self.handshake_done:
                try:
                    bump_handshake_count(self.server_port)
                except NameError:
                    pass
            self.handshake_done = True
            return True
        except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
            return False
        except Exception as e:
            print(f"[!] Handshake error with {self.addr}: {e}")
            return False

class HTTPProtocol(TCPProtocol):
    """HTTP/1.1 over cleartext TCP."""

    protocol_name = "http"

    class HTTPRequest:
        """Parse HTTP request and extract method, path, query parameters, headers, body."""
        def __init__(self, data):
            self.method = ""
            self.path = ""
            self.query_params = {}
            self.headers = {}
            self.body = ""
            self._parse(data)

        def _parse(self, data):
            # Split request line and headers
            parts = data.split(b"\r\n\r\n", 1)
            if not parts:
                return

            headers_part = parts[0]
            self.body = parts[1].decode('utf-8', errors='replace') if len(parts) > 1 else ""

            # Parse request line and headers
            lines = headers_part.split(b"\r\n")
            if not lines:
                return

            # Parse request line: METHOD PATH VERSION
            request_line = lines[0].decode('utf-8', errors='replace')
            parts_line = request_line.split()
            if len(parts_line) >= 2:
                self.method = parts_line[0]
                full_path = parts_line[1]

                # Parse path and query parameters
                if '?' in full_path:
                    self.path, query_string = full_path.split('?', 1)
                    # Parse query parameters
                    for param in query_string.split('&'):
                        if '=' in param:
                            key, value = param.split('=', 1)
                            self.query_params[key] = value
                        else:
                            self.query_params[param] = ""
                else:
                    self.path = full_path
                    self.query_params = {}

            # Parse headers
            for line in lines[1:]:
                if b":" in line:
                    key, value = line.split(b":", 1)
                    self.headers[key.decode('utf-8', errors='replace').lower()] = value.decode('utf-8', errors='replace').strip()

    def _handle_data(self):
        if self.request_ready:
            return
        if b"\r\n\r\n" not in self.read_buffer:
            return
        self.http_request = HTTPProtocol.HTTPRequest(self.read_buffer)
        content_length = int(self.http_request.headers.get("content-length", 0))
        body_start = self.read_buffer.find(b"\r\n\r\n") + 4
        if len(self.read_buffer) - body_start < content_length:
            return
        self.request_ready = True
        self.http_request.body = self.read_buffer[body_start:body_start + content_length].decode(
            "utf-8", errors="replace"
        )
        port = self.server_port
        try:
            bump_request_count(port)
        except NameError:
            pass
        consumed = body_start + content_length
        leftover = self.read_buffer[consumed:]
        self.read_buffer = leftover
        self.requests_on_conn = int(getattr(self, "requests_on_conn", 0)) + 1
        path = self.http_request.path if self.http_request else "/"
        route = self.routes.get(path) if self.routes else None
        if isinstance(route, dict):
            code = route.get("response_code", self.response_code)
            body_tmpl = route.get("response_body", self.response_body)
            headers_src = route.get("response_headers", self.response_headers_raw)
        else:
            code = self.response_code
            body_tmpl = self.response_body
            headers_src = self.response_headers_raw
        body = TCPProtocol.substitute_placeholders(body_tmpl or "", port)
        headers = TCPProtocol.substitute_placeholders(headers_src or {}, port)
        saved_code = self.response_code
        self.response_code = code if code is not None else 200
        self._build_http_response(body, headers)
        self.response_code = saved_code
        client_conn = ""
        if self.http_request and self.http_request.headers:
            client_conn = (self.http_request.headers.get("connection") or "").lower()
        sent_conn = ""
        for hk, hv in (getattr(self, "response_headers_sent", None) or {}).items():
            if str(hk).lower() == "connection":
                sent_conn = str(hv).lower()
                break
        limit = self._close_after_requests()
        want_ka = (
            self._connection_mode() == "keep-alive"
            and "close" not in client_conn
            and "close" not in sent_conn
            and (limit == 0 or self.requests_on_conn < limit)
        )
        if want_ka:
            self.persist = True
            self.request_complete = True
            self.request_ready = False
            self.http_request = None
        else:
            self.persist = False
            self.request_complete = True

    def _build_http_response(self, body, headers_dict):
        status_line = f"HTTP/1.1 {self.response_code} OK\r\n"
        default_headers = {
            "Content-Type": "text/plain; charset=utf-8",
            "Content-Length": str(len(body)),
            "Connection": "keep-alive" if self._connection_mode() == "keep-alive" else "close",
        }
        final_headers = {**default_headers, **headers_dict}
        self.response_headers_sent = final_headers
        headers_str = "".join(f"{k}: {v}\r\n" for k, v in final_headers.items())
        response = status_line + headers_str + "\r\n" + body
        self.write_buffer = response.encode("utf-8")
        TCPProtocol.log_request(
            protocol=self.protocol,
            client_addr=self.addr[0],
            client_port=self.addr[1],
            server_port=self.server_port,
            request_data=self.http_request.body if self.http_request else "",
            response_data=body,
            response_code=self.response_code,
            request_headers=self.http_request.headers if self.http_request else None,
            response_headers=final_headers,
            method=self.http_request.method if self.http_request else None,
            path=self.http_request.path if self.http_request else None,
            query_params=self.http_request.query_params if self.http_request else None,
        )

class HTTPSProtocol(HTTPProtocol, TLSProtocol):
    """HTTP/1.1 over TLS."""

    protocol_name = "https"
    needs_tls = True

class GRPCProtocol(TCPProtocol):
    """gRPC Health Check over cleartext HTTP/2 (owns HPACK + HTTP/2 framing)."""

    protocol_name = "grpc"
    defer_close = True

    HTTP2_PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
    FRAME_DATA = 0x0
    FRAME_HEADERS = 0x1
    FRAME_SETTINGS = 0x4
    FRAME_PING = 0x6
    FRAME_GOAWAY = 0x7
    FRAME_WINDOW_UPDATE = 0x8
    FLAG_END_STREAM = 0x1
    FLAG_END_HEADERS = 0x4
    FLAG_ACK = 0x1
    SERVING_STATUS_NAMES = {
        0: "UNKNOWN",
        1: "SERVING",
        2: "NOT_SERVING",
        3: "SERVICE_UNKNOWN",
    }

    HPACK_STATIC = {
        1: (":authority", ""),
        2: (":method", "GET"),
        3: (":method", "POST"),
        4: (":path", "/"),
        5: (":path", "/index.html"),
        6: (":scheme", "http"),
        7: (":scheme", "https"),
        8: (":status", "200"),
        31: ("content-type", ""),
        54: ("te", "trailers"),
    }

    # RFC 7541 Appendix B Huffman decode table: (symbol, bit_length) by code prefix
    # We use a simple bit-reader approach with the standard codes.
    _HUFFMAN_CODES = {
        0x1ff8: (0, 13), 0x7fffd8: (1, 23), 0xfffffe2: (2, 28), 0xfffffe3: (3, 28),
        0xfffffe4: (4, 28), 0xfffffe5: (5, 28), 0xfffffe6: (6, 28), 0xfffffe7: (7, 28),
        0xfffffe8: (8, 28), 0xffffea: (9, 24), 0x3ffffffc: (10, 30), 0xfffffe9: (11, 28),
        0xfffffea: (12, 28), 0x3ffffffd: (13, 30), 0xfffffeb: (14, 28), 0xfffffec: (15, 28),
        0xfffffed: (16, 28), 0xfffffee: (17, 28), 0xfffffef: (18, 28), 0xffffff0: (19, 28),
        0xffffff1: (20, 28), 0xffffff2: (21, 28), 0x3ffffffe: (22, 30), 0xffffff3: (23, 28),
        0xffffff4: (24, 28), 0xffffff5: (25, 28), 0xffffff6: (26, 28), 0xffffff7: (27, 28),
        0xffffff8: (28, 28), 0xffffff9: (29, 28), 0xffffffa: (30, 28), 0xffffffb: (31, 28),
        0x14: (32, 6), 0x3f8: (33, 10), 0x3f9: (34, 10), 0xffa: (35, 12),
        0x1ff9: (36, 13), 0x15: (37, 6), 0xf8: (38, 8), 0x7fa: (39, 11),
        0x3fa: (40, 10), 0x3fb: (41, 10), 0xf9: (42, 8), 0x7fb: (43, 11),
        0xfa: (44, 8), 0x16: (45, 6), 0x17: (46, 6), 0x18: (47, 6),
        0x0: (48, 5), 0x1: (49, 5), 0x2: (50, 5), 0x19: (51, 6),
        0x1a: (52, 6), 0x1b: (53, 6), 0x1c: (54, 6), 0x1d: (55, 6),
        0x1e: (56, 6), 0x1f: (57, 6), 0x5c: (58, 7), 0xfb: (59, 8),
        0x7ffc: (60, 15), 0x20: (61, 6), 0xffb: (62, 12), 0x3fc: (63, 10),
        0x1ffa: (64, 13), 0x21: (65, 6), 0x5d: (66, 7), 0x5e: (67, 7),
        0x5f: (68, 7), 0x60: (69, 7), 0x61: (70, 7), 0x62: (71, 7),
        0x63: (72, 7), 0x64: (73, 7), 0x65: (74, 7), 0x66: (75, 7),
        0x67: (76, 7), 0x68: (77, 7), 0x69: (78, 7), 0x6a: (79, 7),
        0x6b: (80, 7), 0x6c: (81, 7), 0x6d: (82, 7), 0x6e: (83, 7),
        0x6f: (84, 7), 0x70: (85, 7), 0x71: (86, 7), 0x72: (87, 7),
        0xfc: (88, 8), 0x73: (89, 7), 0xfd: (90, 8), 0x1ffb: (91, 13),
        0x7fff0: (92, 19), 0x1ffc: (93, 13), 0x3ffc: (94, 14), 0x22: (95, 6),
        0x7ffd: (96, 15), 0x3: (97, 5), 0x23: (98, 6), 0x4: (99, 5),
        0x24: (100, 6), 0x5: (101, 5), 0x25: (102, 6), 0x26: (103, 6),
        0x27: (104, 6), 0x6: (105, 5), 0x74: (106, 7), 0x75: (107, 7),
        0x28: (108, 6), 0x29: (109, 6), 0x2a: (110, 6), 0x7: (111, 5),
        0x2b: (112, 6), 0x76: (113, 7), 0x2c: (114, 6), 0x8: (115, 5),
        0x9: (116, 5), 0x2d: (117, 6), 0x77: (118, 7), 0x78: (119, 7),
        0x79: (120, 7), 0x7a: (121, 7), 0x7b: (122, 7), 0x7ffe: (123, 15),
        0x7fc: (124, 11), 0x3ffd: (125, 14), 0x1ffd: (126, 13), 0xffffffc: (127, 28),
        0xfffe6: (128, 20), 0x3fffd2: (129, 22), 0xfffe7: (130, 20), 0xfffe8: (131, 20),
        0x3fffd3: (132, 22), 0x3fffd4: (133, 22), 0x3fffd5: (134, 22), 0x7fffd9: (135, 23),
        0x3fffd6: (136, 22), 0x7fffda: (137, 23), 0x7fffdb: (138, 23), 0x7fffdc: (139, 23),
        0x7fffdd: (140, 23), 0x7fffde: (141, 23), 0xffffeb: (142, 24), 0x7fffdf: (143, 23),
        0xffffec: (144, 24), 0xffffed: (145, 24), 0x3fffd7: (146, 22), 0x7fffe0: (147, 23),
        0xffffee: (148, 24), 0x7fffe1: (149, 23), 0x7fffe2: (150, 23), 0x7fffe3: (151, 23),
        0x7fffe4: (152, 23), 0x1fffdc: (153, 21), 0x3fffd8: (154, 22), 0x7fffe5: (155, 23),
        0x3fffd9: (156, 22), 0x7fffe6: (157, 23), 0x7fffe7: (158, 23), 0xffffef: (159, 24),
        0x3fffda: (160, 22), 0x1fffdd: (161, 21), 0xfffe9: (162, 20), 0x3fffdb: (163, 22),
        0x3fffdc: (164, 22), 0x7fffe8: (165, 23), 0x7fffe9: (166, 23), 0x1fffde: (167, 21),
        0x7fffea: (168, 23), 0x3fffdd: (169, 22), 0x3fffde: (170, 22), 0xfffff0: (171, 24),
        0x1fffdf: (172, 21), 0x3fffdf: (173, 22), 0x7fffeb: (174, 23), 0x7fffec: (175, 23),
        0x1fffe0: (176, 21), 0x1fffe1: (177, 21), 0x3fffe0: (178, 22), 0x1fffe2: (179, 21),
        0x7fffed: (180, 23), 0x3fffe1: (181, 22), 0x7fffee: (182, 23), 0x7fffef: (183, 23),
        0xfffea: (184, 20), 0x3fffe2: (185, 22), 0x3fffe3: (186, 22), 0x3fffe4: (187, 22),
        0x7ffff0: (188, 23), 0x3fffe5: (189, 22), 0x3fffe6: (190, 22), 0x7ffff1: (191, 23),
        0x3ffffe0: (192, 26), 0x3ffffe1: (193, 26), 0xfffeb: (194, 20), 0x7fff1: (195, 19),
        0x3fffe7: (196, 22), 0x7ffff2: (197, 23), 0x3fffe8: (198, 22), 0x1ffffec: (199, 25),
        0x3ffffe2: (200, 26), 0x3ffffe3: (201, 26), 0x3ffffe4: (202, 26), 0x7ffffde: (203, 27),
        0x7ffffdf: (204, 27), 0x3ffffe5: (205, 26), 0xfffff1: (206, 24), 0x1ffffed: (207, 25),
        0x7fff2: (208, 19), 0x1fffe3: (209, 21), 0x3ffffe6: (210, 26), 0x7ffffe0: (211, 27),
        0x7ffffe1: (212, 27), 0x3ffffe7: (213, 26), 0x7ffffe2: (214, 27), 0xfffff2: (215, 24),
        0x1fffe4: (216, 21), 0x1fffe5: (217, 21), 0x3ffffe8: (218, 26), 0x3ffffe9: (219, 26),
        0xffffffd: (220, 28), 0x7ffffe3: (221, 27), 0x7ffffe4: (222, 27), 0x7ffffe5: (223, 27),
        0xfffec: (224, 20), 0xfffff3: (225, 24), 0xfffed: (226, 20), 0x1fffe6: (227, 21),
        0x3fffe9: (228, 22), 0x1fffe7: (229, 21), 0x1fffe8: (230, 21), 0x7ffff3: (231, 23),
        0x3fffea: (232, 22), 0x3fffeb: (233, 22), 0x1ffffee: (234, 25), 0x1ffffef: (235, 25),
        0xfffff4: (236, 24), 0xfffff5: (237, 24), 0x3ffffea: (238, 26), 0x7ffff4: (239, 23),
        0x3ffffeb: (240, 26), 0x7ffffe6: (241, 27), 0x3ffffec: (242, 26), 0x3ffffed: (243, 26),
        0x7ffffe7: (244, 27), 0x7ffffe8: (245, 27), 0x7ffffe9: (246, 27), 0x7ffffea: (247, 27),
        0x7ffffeb: (248, 27), 0xffffffe: (249, 28), 0x7ffffec: (250, 27), 0x7ffffed: (251, 27),
        0x7ffffee: (252, 27), 0x7ffffef: (253, 27), 0x7fffff0: (254, 27), 0x3ffffee: (255, 26),
        0x3fffffff: (256, 30),  # EOS
    }


    @classmethod
    def huffman_decode(cls, data):
        """Decode HPACK Huffman-encoded bytes to a string."""
        if not data:
            return ""
        codes = cls._HUFFMAN_CODES
        bits = 0
        nbits = 0
        out = []
        by_len = {}
        for code, (sym, ln) in codes.items():
            by_len.setdefault(ln, {})[code] = sym

        i = 0
        while i < len(data) or nbits > 0:
            while nbits < 30 and i < len(data):
                bits = (bits << 8) | data[i]
                nbits += 8
                i += 1
            matched = False
            for ln in range(5, 31):
                if nbits < ln:
                    break
                shift = nbits - ln
                code = (bits >> shift) & ((1 << ln) - 1)
                if ln in by_len and code in by_len[ln]:
                    sym = by_len[ln][code]
                    if sym == 256:  # EOS
                        return bytes(out).decode("ascii", errors="replace")
                    out.append(sym)
                    nbits -= ln
                    bits &= (1 << nbits) - 1
                    matched = True
                    break
            if not matched:
                # padding at end
                break
        return bytes(out).decode("ascii", errors="replace")



    @staticmethod
    def read_int(data, pos, prefix_bits):
        """Read HPACK integer with N-bit prefix. Returns (value, new_pos)."""
        mask = (1 << prefix_bits) - 1
        val = data[pos] & mask
        pos += 1
        if val < mask:
            return val, pos
        m = 0
        while pos < len(data):
            b = data[pos]
            pos += 1
            val += (b & 0x7F) << m
            m += 7
            if not (b & 0x80):
                break
        return val, pos



    @staticmethod
    def read_string(data, pos):
        """Read HPACK string (possibly Huffman). Returns (str, new_pos)."""
        if pos >= len(data):
            return "", pos
        huffman = bool(data[pos] & 0x80)
        length, pos = GRPCProtocol.read_int(data, pos, 7)
        raw = data[pos:pos + length]
        pos += length
        if huffman:
            return GRPCProtocol.huffman_decode(raw), pos
        return raw.decode("ascii", errors="replace"), pos



    @staticmethod
    def decode_headers(block):
        """
        Minimal HPACK decoder. Returns dict of header name -> value.
        Handles static-table indexed fields and literals (with/without indexing).
        Dynamic table is ignored (names/values still extracted from literals).
        """
        headers = {}
        pos = 0
        n = len(block)
        while pos < n:
            b = block[pos]
            if b & 0x80:
                # Indexed Header Field
                idx, pos = GRPCProtocol.read_int(block, pos, 7)
                if idx in GRPCProtocol.HPACK_STATIC:
                    name, value = GRPCProtocol.HPACK_STATIC[idx]
                    if value or name not in headers:
                        headers[name] = value
                # else: dynamic table index - skip
            elif b & 0x40:
                # Literal with incremental indexing
                idx, pos = GRPCProtocol.read_int(block, pos, 6)
                if idx == 0:
                    name, pos = GRPCProtocol.read_string(block, pos)
                elif idx in GRPCProtocol.HPACK_STATIC:
                    name = GRPCProtocol.HPACK_STATIC[idx][0]
                else:
                    name = ""
                    # skip unknown dynamic name - try read value anyway
                value, pos = GRPCProtocol.read_string(block, pos)
                if name:
                    headers[name] = value
            elif (b & 0xF0) == 0x00 or (b & 0xF0) == 0x10:
                # Literal without indexing / never indexed
                prefix = 4
                idx, pos = GRPCProtocol.read_int(block, pos, prefix)
                if idx == 0:
                    name, pos = GRPCProtocol.read_string(block, pos)
                elif idx in GRPCProtocol.HPACK_STATIC:
                    name = GRPCProtocol.HPACK_STATIC[idx][0]
                else:
                    name = ""
                value, pos = GRPCProtocol.read_string(block, pos)
                if name:
                    headers[name] = value
            elif b & 0x20:
                # Dynamic table size update - skip
                _, pos = GRPCProtocol.read_int(block, pos, 5)
            else:
                # unknown - advance one byte to avoid infinite loop
                pos += 1
        return headers

    @staticmethod
    def h2_frame(ftype, flags, stream_id, payload=b""):
        length = len(payload)
        return (
            length.to_bytes(3, "big")
            + bytes([ftype, flags])
            + (stream_id & 0x7FFFFFFF).to_bytes(4, "big")
            + payload
        )

    @staticmethod
    def h2_settings(ack=False):
        return GRPCProtocol.h2_frame(
            GRPCProtocol.FRAME_SETTINGS,
            GRPCProtocol.FLAG_ACK if ack else 0,
            0,
            b"",
        )

    @staticmethod
    def h2_headers_block():
        block = b"\x00\x07:status\x03" + b"200"
        block += b"\x00\x0ccontent-type\x10" + b"application/grpc"
        return block

    @staticmethod
    def h2_trailers_block():
        block = b"\x00\x0bgrpc-status\x01" + b"0"
        block += b"\x00\x0cgrpc-message\x00"
        return block

    @staticmethod
    def build_health_message(serving_status=1):
        status = int(serving_status)
        if status not in GRPCProtocol.SERVING_STATUS_NAMES:
            status = 1
        proto = bytes([0x08, status])
        return b"\x00" + len(proto).to_bytes(4, "big") + proto

    @staticmethod
    def build_health_response(stream_id=1, serving_status=1):
        msg = GRPCProtocol.build_health_message(serving_status)
        out = GRPCProtocol.h2_frame(
            GRPCProtocol.FRAME_HEADERS,
            GRPCProtocol.FLAG_END_HEADERS,
            stream_id,
            GRPCProtocol.h2_headers_block(),
        )
        out += GRPCProtocol.h2_frame(GRPCProtocol.FRAME_DATA, 0, stream_id, msg)
        out += GRPCProtocol.h2_frame(
            GRPCProtocol.FRAME_HEADERS,
            GRPCProtocol.FLAG_END_STREAM | GRPCProtocol.FLAG_END_HEADERS,
            stream_id,
            GRPCProtocol.h2_trailers_block(),
        )
        return out

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.h2_preface_seen = False
        self.h2_settings_sent = False
        self.h2_done = False
        self.grpc_req_headers = {}
        self.grpc_req_path = None
        self.grpc_req_ctype = None
        self.grpc_req_method = None
        self.grpc_req_body_hex = ""  # empty -> log shows "-"
        self.grpc_headers_seen = False

    def _handle_data(self):
        self._feed_grpc_http2()

    def _feed_grpc_http2(self):
        if self.h2_done:
            return
        if not self.h2_preface_seen:
            if len(self.read_buffer) < len(GRPCProtocol.HTTP2_PREFACE):
                return
            if not self.read_buffer.startswith(GRPCProtocol.HTTP2_PREFACE):
                print(f"[!] gRPC {self.server_port}: no HTTP/2 preface from {self.addr}")
                self.request_complete = True
                return
            self.h2_preface_seen = True
            self.read_buffer = self.read_buffer[len(GRPCProtocol.HTTP2_PREFACE):]
            self.write_buffer += GRPCProtocol.h2_settings(ack=False)

        MAX_FRAME_SIZE = 16384
        while len(self.read_buffer) >= 9:
            length = int.from_bytes(self.read_buffer[0:3], "big")
            ftype = self.read_buffer[3]
            flags = self.read_buffer[4]
            stream = int.from_bytes(self.read_buffer[5:9], "big") & 0x7FFFFFFF
            if length > MAX_FRAME_SIZE:
                print(f"[!] gRPC {self.server_port}: frame length {length} too large, closing")
                self.request_complete = True
                return
            total = 9 + length
            if len(self.read_buffer) < total:
                break
            payload = self.read_buffer[9:total]
            self.read_buffer = self.read_buffer[total:]

            if ftype == GRPCProtocol.FRAME_SETTINGS:
                if not (flags & GRPCProtocol.FLAG_ACK):
                    self.write_buffer += GRPCProtocol.h2_settings(ack=True)
                continue

            if ftype == GRPCProtocol.FRAME_HEADERS and stream > 0:
                try:
                    decoded = GRPCProtocol.decode_headers(payload)
                except Exception as e:
                    print(f"[!] gRPC {self.server_port}: HPACK decode error: {e}")
                    decoded = {}
                self.grpc_req_headers = dict(decoded)
                self.grpc_req_path = decoded.get(":path")
                self.grpc_req_ctype = decoded.get("content-type")
                self.grpc_req_method = decoded.get(":method")
                if not self.grpc_req_path:
                    for m in (b"/grpc.health.v1.Health/Check",
                              b"grpc.health.v1.Health/Check",
                              b"Health/Check"):
                        if m in payload:
                            self.grpc_req_path = "/grpc.health.v1.Health/Check"
                            break
                if not self.grpc_req_ctype and b"application/grpc" in payload:
                    self.grpc_req_ctype = "application/grpc"
                if self.grpc_req_path:
                    self.grpc_req_headers[":path"] = self.grpc_req_path
                if self.grpc_req_ctype:
                    self.grpc_req_headers["content-type"] = self.grpc_req_ctype
                self.grpc_headers_seen = True
                if flags & GRPCProtocol.FLAG_END_STREAM:
                    self._finish_grpc_response(stream)
                    return
                continue

            if ftype == GRPCProtocol.FRAME_DATA and stream > 0:
                # gRPC message: 1 byte compressed + 4 bytes length + protobuf
                if len(payload) >= 5:
                    msg_len = int.from_bytes(payload[1:5], "big")
                    proto = payload[5:5 + msg_len]
                    if proto:
                        self.grpc_req_body_hex = proto.hex()
                    else:
                        self.grpc_req_body_hex = ""
                elif payload:
                    self.grpc_req_body_hex = payload.hex()
                else:
                    self.grpc_req_body_hex = ""
                if (flags & GRPCProtocol.FLAG_END_STREAM) or self.grpc_headers_seen:
                    self._finish_grpc_response(stream)
                    return
                continue

    def _finish_grpc_response(self, stream):
        if self.h2_done:
            return
        status = self.serving_status
        status_name = GRPCProtocol.SERVING_STATUS_NAMES.get(status, "SERVING")
        self.write_buffer += GRPCProtocol.build_health_response(stream, serving_status=status)
        self.h2_done = True
        self.request_complete = True
        TCPProtocol.log_request(
            protocol=self.protocol,
            client_addr=self.addr[0],
            client_port=self.addr[1],
            server_port=self.server_port,
            request_data=self.grpc_req_body_hex,
            response_data=f"gRPC HealthCheckResponse {{ status: {status_name} ({status}) }}",
            request_headers=self.grpc_req_headers if self.grpc_req_headers else None,
            response_headers={"content-type": "application/grpc", "grpc-status": "0"},
            path=self.grpc_req_path,
            method=self.grpc_req_method or ("POST" if self.grpc_req_path else None),
        )


class GRPCSProtocol(GRPCProtocol, TLSProtocol):
    """gRPC Health Check over TLS."""

    protocol_name = "grpcs"
    needs_tls = True
    defer_close = True

PROTOCOL_CLASSES = {
    "tcp": TCPProtocol,
    "tls": TLSProtocol,
    "http": HTTPProtocol,
    "https": HTTPSProtocol,
    "grpc": GRPCProtocol,
    "grpcs": GRPCSProtocol,
}


def make_protocol_handler(protocol, sock, addr, server_port, response_body,
                          response_code=None, response_headers=None,
                          ssl_context=None, serving_status=1, routes=None):
    cls = PROTOCOL_CLASSES.get(protocol)
    if cls is None:
        raise ValueError(f"Unknown protocol: {protocol}")
    return cls(
        sock=sock,
        addr=addr,
        server_port=server_port,
        response_body=response_body,
        response_code=response_code,
        response_headers=response_headers,
        ssl_context=ssl_context,
        serving_status=serving_status,
        protocol=protocol,
        routes=routes,
    )

# ---------- Server factories ----------
def create_tcp_listener(host, port, protocol, response_body, response_code,
                        response_headers, ssl_context=None, serving_status=1,
                        routes=None, send_on_accept=False):
    """Create non-blocking TCP listening socket (for HTTP, HTTPS, TCP, TLS, gRPC)."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((host, port))
    sock.listen(100)
    sock.setblocking(False)
    config = {
        "type": "listener",
        "protocol": protocol,
        "response_body": response_body,
        "response_code": response_code,
        "response_headers": response_headers,
        "ssl_context": ssl_context,
        "server_port": port,
        "serving_status": serving_status,
        "routes": routes or {},
        "request_count": 0,
        "accept_count": 0,
        "handshake_count": 0,
        "connection": "close",
        "close_after_requests": 0,
        "send_on_accept": bool(send_on_accept),
    }
    return sock, config

def create_udp_server(host, port, response_body):
    """Create non-blocking UDP socket."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((host, port))
    sock.setblocking(False)
    config = {
        "type": "udp",
        "response_body": response_body,
        "server_port": port,
        "request_count": 0,
        "accept_count": 0,
        "handshake_count": 0,
        "connection": "close",
        "close_after_requests": 0,
    }
    return sock, config

# ---------- Live port state (mutable; updated by control API) ----------
# Maps server_port -> listener config dict used on each accept.
PORT_CONFIGS = {}

def bump_port_counter(port, key):
    cfg = PORT_CONFIGS.get(port)
    if cfg is not None:
        cfg[key] = int(cfg.get(key) or 0) + 1

def bump_request_count(port):
    bump_port_counter(port, "request_count")

def bump_accept_count(port):
    bump_port_counter(port, "accept_count")

def bump_handshake_count(port):
    bump_port_counter(port, "handshake_count")


CONTROL_HOST = "127.0.0.1"
CONTROL_PORT = 19999


class _ControlHandler(BaseHTTPRequestHandler):
    """HTTP control plane: change backend response for a given listen port.

    POST /set  JSON body:
      {"port": 18401, "response_code": 503, "response_body": "...",
       "response_headers": {...}, "serving_status": 0, "routes": {...}}
      Only provided fields are updated.

    GET /get?port=18401
      Returns current state for the port (including accept/handshake/request counts).
    """

    def log_message(self, fmt, *args):
        # Keep control traffic quiet unless useful for debugging
        print("[control] " + (fmt % args))

    def _send_json(self, code, obj):
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self):
        parsed = urlparse(self.path)
        if parsed.path != "/get":
            self._send_json(404, {"error": "use GET /get?port=N"})
            return
        qs = parse_qs(parsed.query)
        if "port" not in qs:
            self._send_json(400, {"error": "missing port"})
            return
        try:
            port = int(qs["port"][0])
        except ValueError:
            self._send_json(400, {"error": "invalid port"})
            return
        cfg = PORT_CONFIGS.get(port)
        if cfg is None:
            self._send_json(404, {"error": "unknown port", "port": port})
            return
        self._send_json(200, {
            "port": port,
            "protocol": cfg.get("protocol"),
            "response_code": cfg.get("response_code"),
            "response_body": cfg.get("response_body"),
            "response_headers": cfg.get("response_headers"),
            "serving_status": cfg.get("serving_status"),
            "routes": cfg.get("routes") or {},
            "request_count": int(cfg.get("request_count") or 0),
            "accept_count": int(cfg.get("accept_count") or 0),
            "handshake_count": int(cfg.get("handshake_count") or 0),
            "connection": cfg.get("connection") or "close",
            "close_after_requests": int(cfg.get("close_after_requests") or 0),
        })

    def do_POST(self):
        parsed = urlparse(self.path)
        if parsed.path != "/set":
            self._send_json(404, {"error": "use POST /set"})
            return
        length = int(self.headers.get("Content-Length", 0))
        try:
            body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
        except Exception as e:
            self._send_json(400, {"error": "invalid json", "detail": str(e)})
            return
        if "port" not in body:
            self._send_json(400, {"error": "missing port"})
            return
        try:
            port = int(body["port"])
        except (TypeError, ValueError):
            self._send_json(400, {"error": "invalid port"})
            return
        cfg = PORT_CONFIGS.get(port)
        if cfg is None:
            self._send_json(404, {"error": "unknown port", "port": port})
            return
        for key in ("response_code", "response_body", "response_headers",
                    "serving_status", "routes", "request_count",
                    "accept_count", "handshake_count",
                    "connection", "close_after_requests"):
            if key in body:
                cfg[key] = body[key]
        print(f"[control] port {port} updated: code={cfg.get('response_code')} "
              f"serving_status={cfg.get('serving_status')} "
              f"connection={cfg.get('connection')}")
        self._send_json(200, {
            "ok": True,
            "port": port,
            "response_code": cfg.get("response_code"),
            "response_body": cfg.get("response_body"),
            "response_headers": cfg.get("response_headers"),
            "serving_status": cfg.get("serving_status"),
            "routes": cfg.get("routes") or {},
            "request_count": int(cfg.get("request_count") or 0),
            "accept_count": int(cfg.get("accept_count") or 0),
            "handshake_count": int(cfg.get("handshake_count") or 0),
            "connection": cfg.get("connection") or "close",
            "close_after_requests": int(cfg.get("close_after_requests") or 0),
        })


def start_control_server(host=CONTROL_HOST, port=CONTROL_PORT):
    httpd = HTTPServer((host, port), _ControlHandler)
    thr = threading.Thread(target=httpd.serve_forever, name="back-server-control", daemon=True)
    thr.start()
    print(f"[*] Control API on http://{host}:{port}  (POST /set, GET /get?port=N)")
    return httpd


# ---------- Event loop ----------
def run_server(config):

    sel = selectors.DefaultSelector()
    listeners = []
    used_ports_per_ip = {}

    for ip, services in config.items():
        if ip == "":
            ip = "0.0.0.0"
        used_ports_per_ip.setdefault(ip, set())

        for svc in services:
            ports = svc.get("ports", [])
            if not ports:
                print(f"[!] Skipping {ip}: 'ports' list missing")
                continue

            protocol = svc["protocol"].lower()
            response_body = svc.get("response_body", "")
            response_code = svc.get("response_code")
            response_headers = svc.get("response_headers", {})
            certfile = svc.get("certfile", "server.crt")
            keyfile = svc.get("keyfile", "server.key")
            serving_status = svc.get("serving_status", 1)
            routes = svc.get("routes") or {}
            send_on_accept = bool(svc.get("send_on_accept", False))
            connection = svc.get("connection", "close")
            close_after_requests = int(svc.get("close_after_requests") or 0)

            for port in ports:
                if port in used_ports_per_ip[ip]:
                    print(f"[!] Duplicate port {port} on {ip}, skipping")
                    continue
                used_ports_per_ip[ip].add(port)

                if protocol == "udp":
                    sock, sock_config = create_udp_server(ip, port, response_body)
                    PORT_CONFIGS[port] = sock_config
                    sel.register(sock, selectors.EVENT_READ, data=sock_config)
                    listeners.append(sock)
                    print(f"[*] UDP server on {ip}:{port}")

                elif protocol in ("http", "https", "tcp", "tls", "grpc", "grpcs"):
                    ssl_context = None
                    if protocol in ("https", "tls", "grpcs"):
                        try:
                            if protocol == "grpcs":
                                alpn = ["h2"]
                            elif protocol == "https":
                                alpn = ["http/1.1"]
                            else:
                                alpn = None  # raw tls: no ALPN
                            ssl_context = TLSProtocol.create_ssl_context(certfile, keyfile, alpn=alpn)
                        except Exception as e:
                            print(f"[!] SSL error on {ip}:{port}: {e}, skipping")
                            continue

                    sock, sock_config = create_tcp_listener(
                        ip, port, protocol, response_body,
                        response_code, response_headers, ssl_context,
                        serving_status=serving_status, routes=routes,
                        send_on_accept=send_on_accept)
                    sock_config["connection"] = connection
                    sock_config["close_after_requests"] = close_after_requests
                    PORT_CONFIGS[port] = sock_config
                    sel.register(sock, selectors.EVENT_READ, data=sock_config)
                    listeners.append(sock)
                    proto_name = protocol.upper()
                    print(f"[*] {proto_name} server on {ip}:{port}")

                else:
                    print(f"[!] Unknown protocol '{protocol}' on {ip}:{port}")

    start_control_server()
    print("[*] Entering event loop (Ctrl+C to stop)")
    print("[*] Log format: [PROTOCOL] client:port -> server:port | Method | Path | Params | Headers | Body\n")

    try:
        while True:
            events = sel.select(timeout=None)
            for key, mask in events:
                sock = key.fileobj
                data = key.data
                is_listener = isinstance(data, dict) and data.get("type") in ("listener", "udp")

                # ----- UDP -----
                if is_listener and data["type"] == "udp":
                    req_data, client_addr = sock.recvfrom(4096)
                    request_body = req_data.decode('utf-8', errors='replace')
                    server_port = data["server_port"]
                    response_body = TCPProtocol.substitute_placeholders(data["response_body"], server_port)
                    try:
                        bump_request_count(server_port)
                    except NameError:
                        pass

                    TCPProtocol.log_request(
                        protocol="udp",
                        client_addr=client_addr[0],
                        client_port=client_addr[1],
                        server_port=server_port,
                        request_data=request_body,
                        response_data=response_body
                    )
                    sock.sendto(response_body.encode('utf-8'), client_addr)
                    continue

                # ----- Listener (accept new connections) -----
                if is_listener and data["type"] == "listener" and (mask & selectors.EVENT_READ):
                    client_sock, client_addr = sock.accept()
                    client_sock.setblocking(False)
                    try:
                        bump_accept_count(data["server_port"])
                    except NameError:
                        pass

                    # Wrap with SSL if needed
                    if data["protocol"] in ("https", "tls", "grpcs"):
                        try:
                            client_sock = data["ssl_context"].wrap_socket(
                                client_sock, server_side=True, do_handshake_on_connect=False
                            )
                            client_sock.setblocking(False)
                        except Exception as e:
                            print(f"[!] SSL wrap failed: {e}")
                            client_sock.close()
                            continue

                    state = make_protocol_handler(
                        protocol=data["protocol"],
                        sock=client_sock,
                        addr=client_addr,
                        server_port=data["server_port"],
                        response_body=data["response_body"],
                        response_code=data["response_code"],
                        response_headers=data["response_headers"],
                        ssl_context=data["ssl_context"] if data["protocol"] in ("https", "tls", "grpcs") else None,
                        serving_status=data.get("serving_status", 1),
                        routes=data.get("routes") or {},
                    )
                    state.send_on_accept = bool(data.get("send_on_accept"))

                    # Register for handshake events first if TLS is required
                    if state.needs_tls:
                        sel.register(client_sock, selectors.EVENT_READ | selectors.EVENT_WRITE, data=state)
                    elif state.send_on_accept:
                        state.queue_banner()
                        sel.register(client_sock, selectors.EVENT_WRITE, data=state)
                    else:
                        sel.register(client_sock, selectors.EVENT_READ, data=state)
                    continue

                # ----- Existing connection state -----
                state = data

                # Handle SSL handshake
                if hasattr(state, 'handshake_done') and not state.handshake_done:
                    if state.do_handshake():
                        if getattr(state, "send_on_accept", False):
                            state.queue_banner()
                            sel.modify(state.sock, selectors.EVENT_WRITE, data=state)
                        else:
                            sel.modify(state.sock, selectors.EVENT_READ, data=state)
                    else:
                        # Keep both events during handshake
                        sel.modify(state.sock, selectors.EVENT_READ | selectors.EVENT_WRITE, data=state)
                    continue

                # Read event
                if mask & selectors.EVENT_READ:
                    try:
                        chunk = state.sock.recv(4096)
                        if not chunk:
                            state.close_connection()
                            sel.unregister(state.sock)
                            continue

                        state.feed_data(chunk)
                        if state.write_buffer:
                            sel.modify(state.sock, selectors.EVENT_WRITE, data=state)

                    except ssl.SSLWantReadError:
                        pass
                    except ssl.SSLWantWriteError:
                        sel.modify(state.sock, selectors.EVENT_WRITE, data=state)
                    except BlockingIOError:
                        pass
                    except Exception as e:
                        print(f"[!] Read error: {e}")
                        sel.unregister(state.sock)
                        state.sock.close()

                # Write event
                if mask & selectors.EVENT_WRITE and state.write_buffer:
                    try:
                        sent = state.sock.send(state.write_buffer)
                        state.write_buffer = state.write_buffer[sent:]
                        if not state.write_buffer:
                            if state.request_complete:
                                if getattr(state, "persist", False):
                                    state.request_complete = False
                                    state.request_ready = False
                                    sel.modify(state.sock, selectors.EVENT_READ, data=state)
                                    if getattr(state, "read_buffer", b""):
                                        state.feed_data(b"")
                                        if state.write_buffer:
                                            sel.modify(state.sock, selectors.EVENT_WRITE, data=state)
                                elif getattr(state, "defer_close", False):
                                    sel.modify(state.sock, selectors.EVENT_READ, data=state)
                                else:
                                    state.close_connection()
                                    sel.unregister(state.sock)
                            else:
                                # intermediate frames (HTTP/2 SETTINGS) - go back to reading
                                sel.modify(state.sock, selectors.EVENT_READ, data=state)
                    except ssl.SSLWantReadError:
                        sel.modify(state.sock, selectors.EVENT_READ, data=state)
                    except ssl.SSLWantWriteError:
                        pass
                    except BlockingIOError:
                        pass
                    except Exception as e:
                        print(f"[!] Write error: {e}")
                        sel.unregister(state.sock)
                        state.sock.close()

    except KeyboardInterrupt:
        print("\n[!] Shutting down...")
    finally:
        for s in listeners:
            s.close()
        sel.close()

# ---------- Main ----------
if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} config.json")
        sys.exit(1)

    config_file = sys.argv[1]
    if not os.path.exists(config_file):
        print(f"[!] Config file {config_file} not found")
        sys.exit(1)

    with open(config_file, 'r', encoding='utf-8') as f:
        config = json.load(f)

    run_server(config)
