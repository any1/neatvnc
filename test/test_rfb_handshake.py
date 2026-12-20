"""
RFB protocol handshake tests.

Verifies:
- RFB 3.3: security type sent as U32 (not a list)
- RFB 3.3: no-auth server sends security type 1 as U32
- RFB 3.3: auth failure SecurityResult is just U32 (no reason string)
- RFB 3.3: auth success SecurityResult is U32(0)
- RFB 3.7: auth failure SecurityResult is just U32 (no reason string)
- RFB 3.8: security type sent as a list
- RFB 3.8: auth failure SecurityResult includes reason string
- VeNCrypt: type 19 in RFB 3.8 security list
- VeNCrypt: X509_PLAIN auth success with correct credentials
- VeNCrypt: X509_PLAIN auth failure with wrong password
- VeNCrypt: X509_PLAIN auth failure with wrong username
- SetPixelFormat: true colour with 8, 16 or 32 bpp is accepted
- SetPixelFormat: true colour with any other bpp closes the connection
- RSA-AES: types 5 and 129 in RFB 3.8 security list
- RSA-AES: auth success with correct credentials (AES-128 and AES-256)
- RSA-AES: auth failure with wrong password or wrong username
- RSA-AES: bad client hash or corrupted MAC closes the connection
- RSA-AES: client hash pipelined with the client random

Usage: python3 test_rfb_handshake.py <path-to-rfb-test-server>
"""

import hashlib
import os
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import unittest

try:
    from cryptography.hazmat.primitives import cmac
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
    from cryptography.hazmat.primitives.ciphers import (
        Cipher, algorithms, modes)
    HAVE_CRYPTOGRAPHY = True
except ImportError:
    HAVE_CRYPTOGRAPHY = False


def find_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


SERVER_BIN = None
CLIENT_RSA_KEY = None

RFB_SECURITY_TYPE_RSA_AES = 5
RFB_SECURITY_TYPE_RSA_AES256 = 129


class ServerProcess:
    def __init__(self, auth_mode='none', password=None, username=None):
        self.port = find_free_port()
        self._tmpdir = None
        args = [SERVER_BIN, '--port', str(self.port), '--auth-mode', auth_mode]
        if password:
            args += ['--password', password]
        if username:
            args += ['--username', username]
        if auth_mode == 'vencrypt':
            self._tmpdir = tempfile.mkdtemp(prefix='rfb-test-tls-')
            cert_path = os.path.join(self._tmpdir, 'cert.pem')
            key_path = os.path.join(self._tmpdir, 'key.pem')
            subprocess.run([
                'openssl', 'req', '-x509', '-newkey', 'rsa:2048',
                '-keyout', key_path, '-out', cert_path,
                '-days', '1', '-nodes', '-subj', '/CN=test',
            ], check=True, capture_output=True)
            args += ['--tls-cert', cert_path, '--tls-key', key_path]
        self.proc = subprocess.Popen(
            args, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        # Read lines until we get the READY line (skip debug output)
        while True:
            line = self.proc.stdout.readline().decode().strip()
            if line.startswith('READY'):
                break
            if not line:
                self.proc.kill()
                stderr = self.proc.stderr.read().decode()
                raise RuntimeError(
                    f'Server exited without printing READY\n'
                    f'stderr: {stderr}')

    def stop(self):
        self.proc.send_signal(signal.SIGTERM)
        self.proc.wait(timeout=5)
        if self._tmpdir:
            import shutil
            shutil.rmtree(self._tmpdir, ignore_errors=True)


def vnc_des_encrypt(challenge_hex, password):
    """Use rfb-test-server --encrypt-challenge to compute DES response."""
    result = subprocess.run(
        [SERVER_BIN, '--encrypt-challenge', challenge_hex,
         '--password', password],
        capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError(f'encrypt failed: {result.stderr}')
    return bytes.fromhex(result.stdout.strip())


class RFBConnection:
    def __init__(self, port, version=None):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.settimeout(5)
        self.sock.connect(('127.0.0.1', port))
        if version:
            self.recv_exact(12)  # server version
            self.sock.sendall(version.encode())

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.sock.close()

    def recv_exact(self, n):
        data = b''
        while len(data) < n:
            chunk = self.sock.recv(n - len(data))
            if not chunk:
                raise ConnectionError(
                    f'Connection closed, got {len(data)}/{n} bytes')
            data += chunk
        return data

    def recv_all(self, timeout=2):
        """Read all remaining data until EOF or timeout."""
        self.sock.settimeout(timeout)
        data = b''
        try:
            while True:
                chunk = self.sock.recv(4096)
                if not chunk:
                    break
                data += chunk
        except socket.timeout:
            pass
        return data

    def read_security_type_u32(self):
        data = self.recv_exact(4)
        return struct.unpack('!I', data)[0]

    def read_security_type_list(self):
        count = struct.unpack('!B', self.recv_exact(1))[0]
        if count == 0:
            raise RuntimeError('Server sent 0 security types')
        types = list(self.recv_exact(count))
        return types

    def read_des_challenge(self):
        return self.recv_exact(16)

    def send_des_response(self, response):
        self.sock.sendall(response)

    def choose_security_type(self, sec_type):
        self.sock.sendall(struct.pack('!B', sec_type))

    def read_security_result(self):
        data = self.recv_exact(4)
        return struct.unpack('!I', data)[0]

    # VeNCrypt helpers
    def read_vencrypt_version(self):
        data = self.recv_exact(2)
        return struct.unpack('!BB', data)

    def send_vencrypt_version(self, major, minor):
        self.sock.sendall(struct.pack('!BB', major, minor))

    def read_vencrypt_subtypes(self):
        ok = struct.unpack('!B', self.recv_exact(1))[0]
        n = struct.unpack('!B', self.recv_exact(1))[0]
        types = []
        for _ in range(n):
            t = struct.unpack('!I', self.recv_exact(4))[0]
            types.append(t)
        return ok, types

    def send_vencrypt_subtype(self, subtype):
        self.sock.sendall(struct.pack('!I', subtype))

    def read_vencrypt_subtype_ok(self):
        return struct.unpack('!B', self.recv_exact(1))[0]

    def upgrade_to_tls(self):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        self.sock = ctx.wrap_socket(self.sock)

    def send_vencrypt_plain_auth(self, username, password):
        u = username.encode('utf-8')
        p = password.encode('utf-8')
        self.sock.sendall(struct.pack('!II', len(u), len(p)) + u + p)

    def do_vencrypt_handshake(self):
        """Complete VeNCrypt negotiation through TLS upgrade."""
        types = self.read_security_type_list()
        assert 19 in types, f'VeNCrypt (19) not in security types: {types}'
        self.choose_security_type(19)

        major, minor = self.read_vencrypt_version()
        assert (major, minor) == (0, 2), f'Unexpected VeNCrypt version {major}.{minor}'
        self.send_vencrypt_version(0, 2)

        ok, subtypes = self.read_vencrypt_subtypes()
        assert ok == 0, f'VeNCrypt version not accepted: {ok}'
        assert 262 in subtypes, f'X509_PLAIN (262) not in subtypes: {subtypes}'
        self.send_vencrypt_subtype(262)

        subtype_ok = self.read_vencrypt_subtype_ok()
        assert subtype_ok == 1, f'Subtype not accepted: {subtype_ok}'
        self.upgrade_to_tls()

    def read_security_result_failure(self):
        """Read SecurityResult, expecting failure with reason string."""
        data = self.recv_all()
        assert len(data) > 4, f'Expected SecurityResult with reason, got {len(data)} bytes'
        result = struct.unpack('!I', data[:4])[0]
        assert result == 1, f'Expected SecurityResult 1, got {result}'
        reason_len = struct.unpack('!I', data[4:8])[0]
        assert reason_len > 0, 'Expected non-empty reason string'
        return result, data[8:8 + reason_len].decode('utf-8', errors='replace')

    def read_server_init(self):
        width, height = struct.unpack('!HH', self.recv_exact(4))
        self.recv_exact(16)
        name_len = struct.unpack('!I', self.recv_exact(4))[0]
        self.recv_exact(name_len)
        return width, height

    def do_noauth_init(self):
        types = self.read_security_type_list()
        assert 1 in types, f'NONE (1) not in security types: {types}'
        self.choose_security_type(1)
        assert self.read_security_result() == 0
        self.sock.sendall(struct.pack('!B', 1))
        return self.read_server_init()

    def send_set_pixel_format(self, bpp, depth, red_max, green_max,
                              blue_max, red_shift, green_shift, blue_shift):
        self.sock.sendall(struct.pack(
            '!B3xBBBBHHHBBB3x', 0, bpp, depth, 0, 1,
            red_max, green_max, blue_max,
            red_shift, green_shift, blue_shift))

    def send_fb_update_request(self, incremental, x, y, width, height):
        self.sock.sendall(struct.pack(
            '!BBHHHH', 3, incremental, x, y, width, height))

    def is_closed_by_server(self, timeout=2):
        self.sock.settimeout(timeout)
        try:
            while True:
                if not self.sock.recv(4096):
                    return True
        except socket.timeout:
            return False
        except ConnectionResetError:
            return True


# ---------------------------------------------------------------------------
# Test classes
# ---------------------------------------------------------------------------

PASSWORD = 'testpass'


class TestDESAuth(unittest.TestCase):
    auth_server = None
    noauth_server = None

    @classmethod
    def setUpClass(cls):
        cls.auth_server = ServerProcess('des', PASSWORD)
        cls.noauth_server = ServerProcess('none')

    @classmethod
    def tearDownClass(cls):
        cls.auth_server.stop()
        cls.noauth_server.stop()

    def test_rfb33_gets_security_type_u32(self):
        """RFB 3.3: server sends security type as U32, should be 2 (VNC Auth)."""
        with RFBConnection(self.auth_server.port, 'RFB 003.003\n') as c:
            sec_type = c.read_security_type_u32()
            self.assertEqual(sec_type, 2)
            self.assertEqual(len(c.read_des_challenge()), 16)

    def test_rfb33_noauth_gets_security_none(self):
        """RFB 3.3 with no auth: server sends U32(1) = NONE."""
        with RFBConnection(self.noauth_server.port, 'RFB 003.003\n') as c:
            self.assertEqual(c.read_security_type_u32(), 1)

    def test_rfb33_auth_failure_no_reason(self):
        """RFB 3.3 auth failure: SecurityResult is just U32(1), no reason."""
        with RFBConnection(self.auth_server.port, 'RFB 003.003\n') as c:
            c.read_security_type_u32()
            c.read_des_challenge()
            c.send_des_response(b'\x00' * 16)
            data = c.recv_all()
            self.assertEqual(len(data), 4, f'Expected 4 bytes, got {len(data)}')
            self.assertEqual(struct.unpack('!I', data)[0], 1)

    def test_rfb33_auth_success(self):
        """RFB 3.3 auth success: SecurityResult U32(0)."""
        with RFBConnection(self.auth_server.port, 'RFB 003.003\n') as c:
            c.read_security_type_u32()
            challenge = c.read_des_challenge()
            c.send_des_response(vnc_des_encrypt(challenge.hex(), PASSWORD))
            self.assertEqual(c.read_security_result(), 0)

    def test_rfb37_auth_failure_no_reason(self):
        """RFB 3.7 auth failure: SecurityResult is just U32(1), no reason."""
        with RFBConnection(self.auth_server.port, 'RFB 003.007\n') as c:
            self.assertIn(2, c.read_security_type_list())
            c.choose_security_type(2)
            c.read_des_challenge()
            c.send_des_response(b'\x00' * 16)
            data = c.recv_all()
            self.assertEqual(len(data), 4, f'Expected 4 bytes, got {len(data)}')
            self.assertEqual(struct.unpack('!I', data)[0], 1)

    def test_rfb38_gets_security_type_list(self):
        """RFB 3.8: server sends security type as count + list, includes type 2."""
        with RFBConnection(self.auth_server.port, 'RFB 003.008\n') as c:
            self.assertIn(2, c.read_security_type_list())

    def test_rfb38_auth_failure_with_reason(self):
        """RFB 3.8 auth failure: SecurityResult has U32(1) + reason string."""
        with RFBConnection(self.auth_server.port, 'RFB 003.008\n') as c:
            self.assertIn(2, c.read_security_type_list())
            c.choose_security_type(2)
            c.read_des_challenge()
            c.send_des_response(b'\x00' * 16)
            c.read_security_result_failure()

    def test_rfb38_auth_success(self):
        """RFB 3.8 DES auth success: SecurityResult U32(0)."""
        with RFBConnection(self.auth_server.port, 'RFB 003.008\n') as c:
            self.assertIn(2, c.read_security_type_list())
            c.choose_security_type(2)
            challenge = c.read_des_challenge()
            c.send_des_response(vnc_des_encrypt(challenge.hex(), PASSWORD))
            self.assertEqual(c.read_security_result(), 0)

    def test_rfb37_noauth_skips_security_result(self):
        """RFB 3.7 no-auth: choose type 1, server sends ServerInit (no SecurityResult)."""
        with RFBConnection(self.noauth_server.port, 'RFB 003.007\n') as c:
            types = c.read_security_type_list()
            self.assertIn(1, types)
            c.choose_security_type(1)
            # Send ClientInit (shared=1)
            c.sock.sendall(struct.pack('!B', 1))
            # Should get ServerInit directly (width U16 + height U16 = 64x64)
            data = c.recv_exact(4)
            w, h = struct.unpack('!HH', data)
            self.assertEqual(w, 64)
            self.assertEqual(h, 64)

    def test_rfb38_noauth_sends_security_result(self):
        """RFB 3.8 no-auth: choose type 1, server sends SecurityResult then ServerInit."""
        with RFBConnection(self.noauth_server.port, 'RFB 003.008\n') as c:
            types = c.read_security_type_list()
            self.assertIn(1, types)
            c.choose_security_type(1)
            # Should get SecurityResult U32(0) first
            self.assertEqual(c.read_security_result(), 0)
            # Send ClientInit (shared=1)
            c.sock.sendall(struct.pack('!B', 1))
            # Then ServerInit
            data = c.recv_exact(4)
            w, h = struct.unpack('!HH', data)
            self.assertEqual(w, 64)
            self.assertEqual(h, 64)


VENCRYPT_USERNAME = 'testuser'


class TestVeNCrypt(unittest.TestCase):
    server = None

    @classmethod
    def setUpClass(cls):
        cls.server = ServerProcess('vencrypt', PASSWORD,
                                   username=VENCRYPT_USERNAME)

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def _connect_vencrypt(self):
        """RFB 3.8 handshake + full VeNCrypt negotiation through TLS."""
        c = RFBConnection(self.server.port, 'RFB 003.008\n')
        c.do_vencrypt_handshake()
        return c

    def test_vencrypt_in_security_list(self):
        """RFB 3.8: security type list includes VeNCrypt (19)."""
        with RFBConnection(self.server.port, 'RFB 003.008\n') as c:
            self.assertIn(19, c.read_security_type_list())

    def test_vencrypt_auth_success(self):
        """VeNCrypt X509_PLAIN: correct credentials -> SecurityResult 0."""
        with self._connect_vencrypt() as c:
            c.send_vencrypt_plain_auth(VENCRYPT_USERNAME, PASSWORD)
            result = c.read_security_result()
            self.assertEqual(result, 0)

    def test_vencrypt_auth_failure(self):
        """VeNCrypt X509_PLAIN: wrong password -> SecurityResult 1 + reason."""
        with self._connect_vencrypt() as c:
            c.send_vencrypt_plain_auth(VENCRYPT_USERNAME, 'wrongpass')
            c.read_security_result_failure()

    def test_vencrypt_wrong_username(self):
        """VeNCrypt X509_PLAIN: wrong username -> SecurityResult 1 + reason."""
        with self._connect_vencrypt() as c:
            c.send_vencrypt_plain_auth('wronguser', PASSWORD)
            c.read_security_result_failure()


class TestAuthBypass(unittest.TestCase):
    """Test that selecting an unsupported security type is rejected."""
    auth_server = None
    noauth_server = None

    @classmethod
    def setUpClass(cls):
        cls.auth_server = ServerProcess('des', PASSWORD)
        cls.noauth_server = ServerProcess('none')

    @classmethod
    def tearDownClass(cls):
        cls.auth_server.stop()
        cls.noauth_server.stop()

    def test_rfb38_select_none_when_auth_required(self):
        """Selecting NONE (1) on auth server should fail."""
        with RFBConnection(self.auth_server.port, 'RFB 003.008\n') as c:
            types = c.read_security_type_list()
            self.assertNotIn(1, types)
            c.choose_security_type(1)
            c.read_security_result_failure()

    def test_rfb38_select_vnc_auth_when_noauth(self):
        """Selecting VNC Auth (2) on no-auth server should fail."""
        with RFBConnection(self.noauth_server.port, 'RFB 003.008\n') as c:
            types = c.read_security_type_list()
            self.assertNotIn(2, types)
            c.choose_security_type(2)
            c.read_security_result_failure()

    def test_rfb38_select_invalid_type(self):
        """Selecting a completely invalid type (255) should fail."""
        with RFBConnection(self.auth_server.port, 'RFB 003.008\n') as c:
            c.read_security_type_list()
            c.choose_security_type(255)
            c.read_security_result_failure()

    def test_rfb37_select_none_when_auth_required(self):
        """RFB 3.7: selecting NONE (1) on auth server should fail."""
        with RFBConnection(self.auth_server.port, 'RFB 003.007\n') as c:
            types = c.read_security_type_list()
            self.assertNotIn(1, types)
            c.choose_security_type(1)
            # RFB 3.7: failure is just U32, no reason string
            data = c.recv_all()
            self.assertEqual(len(data), 4, f'Expected 4 bytes, got {len(data)}')
            self.assertEqual(struct.unpack('!I', data)[0], 1)


class TestSetPixelFormat(unittest.TestCase):
    server = None

    @classmethod
    def setUpClass(cls):
        cls.server = ServerProcess('none')

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def _connect(self):
        c = RFBConnection(self.server.port, 'RFB 003.008\n')
        c.do_noauth_init()
        return c

    def _assert_accepted(self, bpp, depth, red_max, green_max, blue_max,
                         red_shift, green_shift, blue_shift):
        with self._connect() as c:
            c.send_set_pixel_format(bpp, depth, red_max, green_max, blue_max,
                                    red_shift, green_shift, blue_shift)
            c.send_fb_update_request(0, 0, 0, 64, 64)
            msg_type = struct.unpack('!B', c.recv_exact(1))[0]
            self.assertEqual(msg_type, 0)

    def _assert_rejected(self, bpp):
        with self._connect() as c:
            c.send_set_pixel_format(bpp, 24, 255, 255, 255, 16, 8, 0)
            self.assertTrue(c.is_closed_by_server())

    def test_bpp32_accepted(self):
        """SetPixelFormat with 32 bpp true colour is accepted."""
        self._assert_accepted(32, 24, 255, 255, 255, 16, 8, 0)

    def test_bpp16_accepted(self):
        """SetPixelFormat with 16 bpp true colour is accepted."""
        self._assert_accepted(16, 16, 31, 63, 31, 11, 5, 0)

    def test_bpp8_accepted(self):
        """SetPixelFormat with 8 bpp true colour is accepted."""
        self._assert_accepted(8, 8, 7, 7, 3, 5, 2, 0)

    def test_bpp24_rejected(self):
        """SetPixelFormat with 24 bpp true colour closes the connection."""
        self._assert_rejected(24)

    def test_bpp0_rejected(self):
        """SetPixelFormat with 0 bpp true colour closes the connection."""
        self._assert_rejected(0)

    def test_bpp1_rejected(self):
        """SetPixelFormat with 1 bpp true colour closes the connection."""
        self._assert_rejected(1)

    def test_bpp64_rejected(self):
        """SetPixelFormat with 64 bpp true colour closes the connection."""
        self._assert_rejected(64)

    def test_bpp255_rejected(self):
        """SetPixelFormat with 255 bpp true colour closes the connection."""
        self._assert_rejected(255)


class EAXCipher:
    """AES-EAX with the RFB RSA-AES nonce: a 128-bit little-endian counter."""

    def __init__(self, key):
        self.key = key
        self.counter = 0

    def _omac(self, tag, data):
        c = cmac.CMAC(algorithms.AES(self.key))
        c.update(bytes(15) + bytes([tag]) + data)
        return c.finalize()

    def _ctr(self, iv, data):
        cipher = Cipher(algorithms.AES(self.key), modes.CTR(iv))
        ctx = cipher.encryptor()
        return ctx.update(data) + ctx.finalize()

    def _next_nonce(self):
        nonce = self.counter.to_bytes(16, 'little')
        self.counter += 1
        return nonce

    def _mac(self, n, ad, ciphertext):
        h = self._omac(1, ad)
        c = self._omac(2, ciphertext)
        return bytes(a ^ b ^ d for a, b, d in zip(n, h, c))

    def encrypt(self, plaintext, ad):
        n = self._omac(0, self._next_nonce())
        ciphertext = self._ctr(n, plaintext)
        return ciphertext, self._mac(n, ad, ciphertext)

    def decrypt(self, ciphertext, ad, mac):
        n = self._omac(0, self._next_nonce())
        if self._mac(n, ad, ciphertext) != mac:
            raise ValueError('RSA-AES message authentication failed')
        return self._ctr(n, ciphertext)


RSA_AES_PARAMS = {
    RFB_SECURITY_TYPE_RSA_AES: (hashlib.sha1, 16, 16),
    RFB_SECURITY_TYPE_RSA_AES256: (hashlib.sha256, 32, 32),
}


class RSAAESConnection(RFBConnection):
    """RFB connection that speaks the RSA-AES security type."""

    def __init__(self, port, sec_type):
        self.sec_type = sec_type
        self.hash_fn, self.key_len, self.random_len = RSA_AES_PARAMS[sec_type]
        self.client_key = CLIENT_RSA_KEY
        self.enc = None
        self.dec = None
        self.plain_buffer = b''
        super().__init__(port, 'RFB 003.008\n')

    @staticmethod
    def _encode_pub_key(pub):
        numbers = pub.public_numbers()
        key_len = (pub.key_size + 7) // 8
        return (struct.pack('!I', pub.key_size) +
                numbers.n.to_bytes(key_len, 'big') +
                numbers.e.to_bytes(key_len, 'big'))

    def read_server_pub_key(self):
        bits = struct.unpack('!I', self.recv_exact(4))[0]
        key_len = (bits + 7) // 8
        n = int.from_bytes(self.recv_exact(key_len), 'big')
        e = int.from_bytes(self.recv_exact(key_len), 'big')
        self.server_pub = rsa.RSAPublicNumbers(e, n).public_key()
        self.server_pub_msg = self._encode_pub_key(self.server_pub)

    def send_client_pub_key(self):
        self.client_pub_msg = self._encode_pub_key(
            self.client_key.public_key())
        self.sock.sendall(self.client_pub_msg)

    def read_server_random(self):
        length = struct.unpack('!H', self.recv_exact(2))[0]
        ciphertext = self.recv_exact(length)
        self.server_random = self.client_key.decrypt(
            ciphertext, padding.PKCS1v15())
        assert len(self.server_random) == self.random_len

    def make_client_random_msg(self):
        self.client_random = os.urandom(self.random_len)
        ciphertext = self.server_pub.encrypt(
            self.client_random, padding.PKCS1v15())
        return struct.pack('!H', len(ciphertext)) + ciphertext

    def start_encryption(self):
        client_key = self.hash_fn(
            self.server_random + self.client_random).digest()
        server_key = self.hash_fn(
            self.client_random + self.server_random).digest()
        self.enc = EAXCipher(client_key[:self.key_len])
        self.dec = EAXCipher(server_key[:self.key_len])

    def encrypt_msg(self, payload):
        length = struct.pack('!H', len(payload))
        ciphertext, mac = self.enc.encrypt(payload, length)
        return length + ciphertext + mac

    def send_encrypted(self, payload):
        self.sock.sendall(self.encrypt_msg(payload))

    def _recv_encrypted_msg(self):
        length_be = super().recv_exact(2)
        length = struct.unpack('!H', length_be)[0]
        ciphertext = super().recv_exact(length)
        mac = super().recv_exact(16)
        return self.dec.decrypt(ciphertext, length_be, mac)

    def recv_exact(self, n):
        if not self.dec:
            return super().recv_exact(n)
        while len(self.plain_buffer) < n:
            self.plain_buffer += self._recv_encrypted_msg()
        data = self.plain_buffer[:n]
        self.plain_buffer = self.plain_buffer[n:]
        return data

    def recv_all(self, timeout=2):
        self.sock.settimeout(timeout)
        try:
            while True:
                self.plain_buffer += self._recv_encrypted_msg()
        except (socket.timeout, ConnectionError):
            pass
        data = self.plain_buffer
        self.plain_buffer = b''
        return data

    def server_hash(self):
        return self.hash_fn(self.server_pub_msg + self.client_pub_msg).digest()

    def client_hash(self):
        return self.hash_fn(self.client_pub_msg + self.server_pub_msg).digest()

    def do_key_exchange(self):
        types = self.read_security_type_list()
        assert self.sec_type in types, \
            f'{self.sec_type} not in security types: {types}'
        self.choose_security_type(self.sec_type)
        self.read_server_pub_key()
        self.send_client_pub_key()
        self.read_server_random()
        self.sock.sendall(self.make_client_random_msg())
        self.start_encryption()

    def do_handshake(self):
        """Complete RSA-AES negotiation up to the credentials request."""
        self.do_key_exchange()
        assert self.recv_exact(len(self.server_hash())) == self.server_hash()
        self.send_encrypted(self.client_hash())
        subtype = struct.unpack('!B', self.recv_exact(1))[0]
        assert subtype == 1, f'Unexpected credentials subtype: {subtype}'

    def send_credentials(self, username, password):
        u = username.encode('utf-8')
        p = password.encode('utf-8')
        self.send_encrypted(struct.pack('!B', len(u)) + u +
                            struct.pack('!B', len(p)) + p)


RSA_AES_USERNAME = 'testuser'


@unittest.skipUnless(HAVE_CRYPTOGRAPHY, 'python cryptography not available')
class TestRSAAES(unittest.TestCase):
    server = None

    @classmethod
    def setUpClass(cls):
        cls.server = ServerProcess('rsa-aes', PASSWORD,
                                   username=RSA_AES_USERNAME)

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def _connect(self, sec_type):
        c = RSAAESConnection(self.server.port, sec_type)
        c.do_handshake()
        return c

    def _assert_auth_success(self, sec_type):
        with self._connect(sec_type) as c:
            c.send_credentials(RSA_AES_USERNAME, PASSWORD)
            self.assertEqual(c.read_security_result(), 0)
            c.send_encrypted(struct.pack('!B', 1))
            self.assertEqual(c.read_server_init(), (64, 64))

    def test_rsa_aes_in_security_list(self):
        """RFB 3.8: security type list includes RSA-AES (5) and RSA-AES256 (129)."""
        with RFBConnection(self.server.port, 'RFB 003.008\n') as c:
            types = c.read_security_type_list()
            self.assertIn(RFB_SECURITY_TYPE_RSA_AES, types)
            self.assertIn(RFB_SECURITY_TYPE_RSA_AES256, types)
            self.assertNotIn(2, types)

    def test_rsa_aes_auth_success(self):
        """RSA-AES: correct credentials -> SecurityResult 0 and ServerInit."""
        self._assert_auth_success(RFB_SECURITY_TYPE_RSA_AES)

    def test_rsa_aes256_auth_success(self):
        """RSA-AES256: correct credentials -> SecurityResult 0 and ServerInit."""
        self._assert_auth_success(RFB_SECURITY_TYPE_RSA_AES256)

    def test_rsa_aes_wrong_password(self):
        """RSA-AES: wrong password -> SecurityResult 1 + reason."""
        with self._connect(RFB_SECURITY_TYPE_RSA_AES) as c:
            c.send_credentials(RSA_AES_USERNAME, 'wrongpass')
            c.read_security_result_failure()

    def test_rsa_aes256_wrong_password(self):
        """RSA-AES256: wrong password -> SecurityResult 1 + reason."""
        with self._connect(RFB_SECURITY_TYPE_RSA_AES256) as c:
            c.send_credentials(RSA_AES_USERNAME, 'wrongpass')
            c.read_security_result_failure()

    def test_rsa_aes_wrong_username(self):
        """RSA-AES: wrong username -> SecurityResult 1 + reason."""
        with self._connect(RFB_SECURITY_TYPE_RSA_AES) as c:
            c.send_credentials('wronguser', PASSWORD)
            c.read_security_result_failure()

    def test_rsa_aes_bad_client_hash(self):
        """RSA-AES: wrong client hash closes the connection."""
        with RSAAESConnection(self.server.port,
                              RFB_SECURITY_TYPE_RSA_AES) as c:
            c.do_key_exchange()
            c.recv_exact(len(c.server_hash()))
            c.send_encrypted(bytes(len(c.client_hash())))
            self.assertTrue(c.is_closed_by_server())

    def test_rsa_aes_bad_mac(self):
        """RSA-AES: message with a corrupted MAC closes the connection."""
        with RSAAESConnection(self.server.port,
                              RFB_SECURITY_TYPE_RSA_AES) as c:
            c.do_key_exchange()
            c.recv_exact(len(c.server_hash()))
            msg = bytearray(c.encrypt_msg(c.client_hash()))
            msg[-1] ^= 0xff
            c.sock.sendall(msg)
            self.assertTrue(c.is_closed_by_server())

    def test_rsa_aes_pipelined_client_hash(self):
        """RSA-AES: client random and client hash sent in one segment."""
        with RSAAESConnection(self.server.port,
                              RFB_SECURITY_TYPE_RSA_AES) as c:
            types = c.read_security_type_list()
            self.assertIn(RFB_SECURITY_TYPE_RSA_AES, types)
            c.choose_security_type(RFB_SECURITY_TYPE_RSA_AES)
            c.read_server_pub_key()
            c.send_client_pub_key()
            c.read_server_random()
            msg = c.make_client_random_msg()
            c.start_encryption()
            c.sock.sendall(msg + c.encrypt_msg(c.client_hash()))
            self.assertEqual(c.recv_exact(len(c.server_hash())),
                             c.server_hash())
            self.assertEqual(struct.unpack('!B', c.recv_exact(1))[0], 1)
            c.send_credentials(RSA_AES_USERNAME, PASSWORD)
            self.assertEqual(c.read_security_result(), 0)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(f'Usage: {sys.argv[0]} <path-to-rfb-test-server>', file=sys.stderr)
        sys.exit(1)
    SERVER_BIN = sys.argv[1]
    # Remove our arg so unittest doesn't see it
    sys.argv = sys.argv[:1]
    if HAVE_CRYPTOGRAPHY:
        CLIENT_RSA_KEY = rsa.generate_private_key(65537, 2048)
    unittest.main(verbosity=2)
