"""纵密采集契约。只使用隔离目录、合成协议帧和模拟服务管理器。"""

import base64
from contextlib import contextmanager
import errno
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import ssl
import stat
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from vertical_backup import __main__ as command
from vertical_backup import host, install, provision, protocol, service, verified
from package_delta import collector_archive

ADDRESSES = ['10.0.0.1', '10.0.0.2', '10.0.0.3', '10.1.0.1', '10.1.0.2', '10.1.0.3']
SCRIPT = b"""#!/usr/bin/env bash
set -Eeuo pipefail

#
readonly TARGET_DEVICE='MskDSP'
readonly LOCAL_RTU_ADDRESS='10.0.0.1'
readonly LOCAL_SECURITY_ADDRESS='10.0.0.2'
readonly LOCAL_GATEWAY_ADDRESS='10.0.0.3'
readonly REMOTE_RTU_ADDRESS='10.1.0.1'
readonly REMOTE_SECURITY_ADDRESS='10.1.0.2'
readonly REMOTE_GATEWAY_ADDRESS='10.1.0.3'
exit 99
"""
TABLES = {
    'network': b'port,6,3,10.0.0.1,255.255.255.0,0,\r\n',
    'routes': b'',
    'tunnels': b'peer,7,0,10.0.0.1,10.0.0.2,primary.pem,10.0.0.3,backup.pem,24,10240,\n',
    'policies': '1,7,2,10.1.0.1,10.1.0.2,10.2.0.1,10.2.0.2,2,1,0,65535,104,104,站点,\r\n'.encode('gbk'),
}
CATALOG = (b'/log/cert_files/primary.pem,5,fixture\n/log/cert_files/backup.pem,5,fixture\n'
           b'/log/cert_files/admin.pem,4,fixture\n/log/unused.cer,5,fixture\n')
CREDENTIALS = {'operator': {'username': 'fixture2', 'password': 'operator-fixture'},
               'administrator': {'username': 'fixture1', 'password': 'admin-fixture'}}
SOURCES = {'network': 'ip.txt', 'routes': 'route.txt', 'tunnels': 'tunnel.txt', 'policies': 'rule.txt'}


def frame(command, value, data=b''):
    return struct.pack('>ii', command, value) + data


def transfer(name, data):
    response = ('/log/' + name).encode()
    blocks = b''.join(frame(5, len(data[i:i+89]), data[i:i+89]) for i in range(0, len(data), 89))
    return frame(4, 1, bytes([len(response)]) + response) + blocks + frame(6, 1)


def auth_reply(expired=False):
    return frame(12, 17, bytes((0, 2 if expired else 0, 14)) + b'20241223123456')


def auth(role, role_override=None, expired=False, version=b'V1.0\n'):
    account = f'fixture{role},{role_override or role},fixture,0,0,0,0,0,\n'.encode()
    return auth_reply(expired) + transfer('account.txt', account) + transfer('version.txt', version)


class Channel:
    """每次只交付三个字节，模拟 TLS 拆包。"""

    def __init__(self, source, disconnect=None):
        self.source = bytearray(source)
        self.disconnect = disconnect
        self.sent = []

    def settimeout(self, value):
        if value <= 0:
            raise AssertionError('超时参数必须为正数')

    def recv(self, count):
        if not self.source and self.disconnect is not None:
            raise self.disconnect
        n = min(3, count)
        data = bytes(self.source[:n])
        del self.source[:n]
        return data

    def sendall(self, packet):
        self.sent.append(bytes(packet))

    def __enter__(self):
        return self

    def __exit__(self, *errors):
        pass


def empty_sessions():
    tables = b''.join(transfer(name, b'') for name in SOURCES.values())
    return [Channel(auth(2) + tables * 2), Channel(auth(1) + transfer('certlist.txt', b'') * 2)]


def broken_ack(source):
    channel = Channel(source)

    def send(packet):
        channel.sent.append(packet)
        if packet == frame(6, 0):
            raise BrokenPipeError('内部敏感测试文字')

    channel.sendall = send
    return channel


class ProtocolTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # 只在 CI 临时生成无业务用途的证书和密钥。测试不访问系统账号或实际装置。
        temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temporary.cleanup)
        root = Path(temporary.name)
        cls.fixture_dir = root
        certificate, key = root / 'fixture.pem', root / 'fixture.key'
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                        '-subj', '/CN=fixture.invalid', '-keyout', str(key), '-out', str(certificate)],
                       check=True, capture_output=True, timeout=30)
        cls.pem = certificate.read_bytes()
        cls.der = ssl.PEM_cert_to_DER_cert(cls.pem.decode())
        cls.authorization = {'version': 1, **CREDENTIALS,
                             'tls': {'server_name': 'fixture.invalid', 'ca_pem': cls.pem.decode(),
                                     'client_certificate_pem': cls.pem.decode(),
                                     'client_private_key_pem': key.read_text()}}

    def test_only_explicit_tls_trust_and_authenticated_roles(self):
        context = protocol.tls_context(self.authorization)
        self.assertTrue(context.check_hostname)
        self.assertEqual(context.verify_mode, ssl.CERT_REQUIRED)
        self.assertGreaterEqual(context.minimum_version, ssl.TLSVersion.TLSv1_2)
        for field, value in [('version', True), ('operator', CREDENTIALS['administrator']),
                             ('tls', {**self.authorization['tls'], 'target': 'other.invalid'}),
                             ('tls', {**self.authorization['tls'], 'server_certificate_sha256': 'bad'})]:
            with self.subTest(field=field), self.assertRaises(ValueError):
                protocol.tls_context({**self.authorization, field: value})

    def managed_wire(self, trust):
        tls = self.authorization['tls']
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / 'cert').write_bytes(self.pem)
            (directory / 'key').write_text(tls['client_private_key_pem'])
            archive = subprocess.run(['openssl', 'pkcs12', '-export', '-in', 'cert', '-inkey', 'key',
                                      '-passout', 'stdin'], cwd=temp, input=b'fixture-pass\n',
                                     capture_output=True, check=True, timeout=10).stdout
        accounts = {role: {'username': account['username'], 'login_digest': hashlib.new(
            'sm3', (account['username'] + account['password']).encode()).hexdigest().upper()}
            for role, account in CREDENTIALS.items()}
        return {'version': 2, **accounts, 'tls': {'server_name': 'NARI', 'trust_der': [base64.b64encode(trust).decode()],
                'identity_pkcs12': base64.b64encode(archive).decode(), 'unlock': 'fixture-pass'}}

    def test_managed_profile_import_uses_existing_login_contract_and_no_account_password(self):
        wire = self.managed_wire(self.der)
        raw = provision.convert(wire)
        for secret in (b'operator-fixture', b'admin-fixture', b'fixture-pass', b'identity_pkcs12'):
            self.assertNotIn(secret, raw)
        saved = host.parse_authorization(raw)
        self.assertEqual(saved['tls']['server_certificate_sha256'], hashlib.sha256(self.der).hexdigest())
        context = protocol.tls_context(saved)
        self.assertTrue(context.check_hostname)
        self.assertEqual(context.verify_mode, ssl.CERT_REQUIRED)
        first, second = Channel(auth(2)), Channel(auth(2))
        for channel, account in ((first, CREDENTIALS['operator']), (second, saved['operator'])):
            protocol.Reader(channel, time.monotonic() + 5).login(account, 2, mock.Mock())
        self.assertEqual(first.sent, second.sent)
        for bad in ({**wire, 'operator': CREDENTIALS['operator']}, {**wire, 'extra': 'invalid'},
                    {**wire, 'tls': {**wire['tls'], 'server_name': 'other.invalid'}},
                    {**wire, 'tls': {**wire['tls'], 'unlock': 'wrong'}}):
            with self.assertRaises(ValueError):
                provision.convert(bad)

    def managed_tls_pair(self):
        """临时签发固定服务名的叶证书，服务端也要求客户端出示配套身份。"""
        root = self.fixture_dir
        (root / 'leaf.ext').write_text('basicConstraints=critical,CA:FALSE\nsubjectAltName=DNS:NARI\n'
                                       'extendedKeyUsage=serverAuth\n')
        for command in (
                ['req', '-new', '-newkey', 'rsa:2048', '-nodes', '-subj', '/CN=NARI',
                 '-keyout', 'leaf.key', '-out', 'leaf.csr'],
                ['x509', '-req', '-in', 'leaf.csr', '-CA', 'fixture.pem', '-CAkey', 'fixture.key',
                 '-extfile', 'leaf.ext', '-set_serial', '2', '-days', '1', '-out', 'leaf.pem']):
            subprocess.run(['openssl', *command], cwd=root, capture_output=True, check=True, timeout=30)
        der = ssl.PEM_cert_to_DER_cert((root / 'leaf.pem').read_text())
        saved = host.parse_authorization(provision.convert(self.managed_wire(der)))
        server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        server.load_cert_chain(root / 'leaf.pem', root / 'leaf.key')
        server.load_verify_locations(cadata=self.pem.decode())
        server.verify_mode = ssl.CERT_REQUIRED
        return saved, server, der

    def handshake(self, context, server, name):
        incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        client = context.wrap_bio(incoming, outgoing, server_hostname=name)
        peer = server.wrap_bio(outgoing, incoming, server_side=True)
        pending = [client, peer]
        for _ in range(10):
            for endpoint in pending.copy():
                try:
                    endpoint.do_handshake()
                except ssl.SSLWantReadError:
                    continue
                pending.remove(endpoint)
            if not pending:
                self.assertEqual(peer.getpeercert(binary_form=True), self.der)
                return client
        self.fail('模拟双向证书握手未在预期轮次结束')

    def test_managed_trust_matches_the_issued_leaf_and_still_checks_the_service_name(self):
        saved, server, der = self.managed_tls_pair()
        context = protocol.tls_context(saved)
        self.assertEqual(self.handshake(context, server, 'NARI').getpeercert(binary_form=True), der)
        with self.assertRaises(ssl.SSLCertVerificationError):
            self.handshake(context, server, 'other.invalid')
        with self.assertRaises(ValueError):
            protocol.tls_context({**saved, 'tls': {**saved['tls'], 'server_certificate_sha256': '0' * 64}})

    def test_managed_collection_negotiates_device_suite_and_keeps_existing_tls_settings(self):
        saved, server, der = self.managed_tls_pair()
        source = mock.MagicMock()
        source.credentials.return_value = saved
        with mock.patch.object(subprocess, 'run') as policy:
            baseline = protocol.tls_context(saved)
            manual = protocol.tls_context(self.authorization, for_collection=True)
            policy.assert_not_called()
            # 从采集入口创建真实上下文，仅替换会发出装置请求的部分。
            policy.return_value.stdout = b'ECDHE-RSA-AES256-GCM-SHA384:AES256-GCM-SHA384\n'
            with mock.patch.object(protocol, 'collect', return_value=(TABLES, {})) as collect:
                self.assertEqual(service.read_device(source)[0], 'ready')
                collect.assert_called_once()
                context = collect.call_args.args[1]
        original = [item['name'] for item in baseline.get_ciphers()]
        self.assertEqual([item['name'] for item in manual.get_ciphers()], original)
        expected = original if 'AES256-GCM-SHA384' in original else original + ['AES256-GCM-SHA384']
        self.assertEqual([item['name'] for item in context.get_ciphers()], expected)
        self.assertEqual(context.minimum_version, ssl.TLSVersion.TLSv1_2)
        self.assertEqual(context.maximum_version, baseline.maximum_version)
        self.assertEqual(context.verify_mode, ssl.CERT_REQUIRED)
        self.assertTrue(context.check_hostname)
        if hasattr(baseline, 'security_level'):
            self.assertEqual(context.security_level, baseline.security_level)
        server.maximum_version = ssl.TLSVersion.TLSv1_2
        for suite in ('ECDHE-RSA-AES256-GCM-SHA384', 'AES256-GCM-SHA384'):
            with self.subTest(suite=suite):
                server.set_ciphers(suite)
                client = self.handshake(context, server, 'NARI')
                self.assertEqual(client.version(), 'TLSv1.2')
                self.assertEqual(client.cipher()[0], suite)
                self.assertEqual(client.getpeercert(binary_form=True), der)
                with self.assertRaises(ssl.SSLCertVerificationError):
                    self.handshake(context, server, 'other.invalid')

    def test_collection_adds_only_the_exact_suite_allowed_by_local_policy_once(self):
        # 固定为缺少现场套件的客户端，避免测试结果依赖运行器的 Python 默认列表。
        allowed = b'ECDHE-RSA-AES256-GCM-SHA384:AES256-GCM-SHA384:AES128-GCM-SHA256\n'
        for answer in (allowed, b'ECDHE-RSA-AES256-GCM-SHA384:DHE-RSA-AES256-GCM-SHA384\n',
                       FileNotFoundError(), subprocess.TimeoutExpired('openssl', 1),
                       subprocess.CalledProcessError(1, 'openssl')):
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            context.set_ciphers('ECDHE-RSA-AES256-GCM-SHA384')
            expected = [item['name'] for item in context.get_ciphers()]
            with self.subTest(answer=answer), mock.patch.object(subprocess, 'run') as query, \
                    mock.patch.dict(os.environ, {'OPENSSL_CONF': '/fixture/openssl.cnf', 'UNRELATED': 'fixture'}):
                if isinstance(answer, bytes):
                    query.return_value.stdout = answer
                else:
                    query.side_effect = answer
                protocol._collection_ciphers(context)
                if answer == allowed:
                    expected.append('AES256-GCM-SHA384')
                    protocol._collection_ciphers(context)
                query.assert_called_once()
                self.assertEqual(query.call_args.args[0], ['/usr/bin/openssl', 'ciphers', '-s', '-tls1_2'])
                self.assertEqual(query.call_args.kwargs['stdin'], subprocess.DEVNULL)
                self.assertLessEqual(query.call_args.kwargs['timeout'], 1)
                self.assertTrue(query.call_args.kwargs['check'])
                self.assertEqual(query.call_args.kwargs['env']['OPENSSL_CONF'], '/fixture/openssl.cnf')
                self.assertNotIn('UNRELATED', query.call_args.kwargs['env'])
                self.assertEqual([item['name'] for item in context.get_ciphers()], expected)

    def test_pin_mismatch_closes_before_login(self):
        config = {**self.authorization['tls'], 'server_certificate_sha256': '0' * 64}
        channel = mock.MagicMock()
        channel.wrap_socket.return_value.__enter__.return_value.getpeercert.return_value = self.der
        with mock.patch.object(protocol.socket, 'socket') as create:
            with self.assertRaises(protocol.Unauthorized) as failure:
                with protocol.connection(config, channel, time.monotonic() + 10):
                    self.fail('证书不匹配不能进入登录阶段')
            self.assertEqual(failure.exception.reason, 'tls_certificate_failed')
            transport = create.return_value.__enter__.return_value
            transport.setsockopt.assert_called_once_with(protocol.socket.SOL_SOCKET, protocol.socket.SO_BINDTODEVICE,
                                                         b'eth0.108\0')
            transport.bind.assert_called_once_with(('11.22.33.2', 0))
            transport.connect.assert_called_once_with(('11.22.33.44', 8888))
            channel.wrap_socket.return_value.__enter__.return_value.sendall.assert_not_called()

    def test_missing_maintenance_address_never_falls_back_to_another_interface(self):
        with mock.patch.object(protocol.socket, 'socket') as create:
            transport = create.return_value.__enter__.return_value
            transport.bind.side_effect = OSError('未配置维护地址')
            with self.assertRaises(OSError):
                with protocol.connection(self.authorization['tls'], mock.Mock(), time.monotonic() + 10):
                    self.fail('维护地址不可用时禁止建立 TLS')
            transport.connect.assert_not_called()
            create.assert_called_once()

    def test_disconnected_before_tls_login_is_not_a_credential_rejection(self):
        with mock.patch.object(protocol.socket, 'socket'):
            context = mock.Mock()
            context.wrap_socket.side_effect = ssl.SSLEOFError()
            with self.assertRaises(ssl.SSLEOFError):
                with protocol.connection(self.authorization['tls'], context, time.monotonic() + 10):
                    self.fail('握手断流不能发送认证资料')
            for error, reason in ((ssl.SSLCertVerificationError(), 'tls_certificate_failed'),
                                  (ssl.SSLError(), 'tls_handshake_failed')):
                context.wrap_socket.reset_mock()
                context.wrap_socket.side_effect = error
                with self.subTest(reason=reason), self.assertRaises(protocol.Unauthorized) as failure:
                    with protocol.connection(self.authorization['tls'], context, time.monotonic() + 10):
                        self.fail('握手失败时不能进入登录')
                self.assertEqual(failure.exception.reason, reason)
                context.wrap_socket.assert_called_once()

    def test_maintenance_after_connect_preempts_the_tls_handshake(self):
        context = mock.Mock()
        check = mock.Mock(side_effect=host.Busy())
        with mock.patch.object(protocol.socket, 'socket') as create, self.assertRaises(host.Busy):
            with protocol.connection(self.authorization['tls'], context, time.monotonic() + 10, check):
                self.fail('前台维护已经开始，不能握手')
        transport = create.return_value.__enter__.return_value
        transport.connect.assert_called_once_with(protocol.ENDPOINT)
        check.assert_called_once_with(transport)
        context.wrap_socket.assert_not_called()

    def test_maintenance_before_login_or_during_download_aborts_only_this_collection(self):
        for before in (True, False):
            first = Channel(auth(2) + transfer('ip.txt', TABLES['network']))
            def check(own=None):
                if own is first and (before or any(b'ip.txt' in packet for packet in first.sent)):
                    raise host.Busy()
            gate = mock.Mock()
            with self.subTest(before=before), mock.patch.object(protocol, 'connection', return_value=first) as connect:
                with self.assertRaises(host.Busy):
                    protocol.collect(self.authorization, object(), gate, check)
                connect.assert_called_once()
                if before:
                    self.assertEqual(first.sent, [])
                    gate.assert_not_called()
                else:
                    self.assertNotIn(b'route.txt', b''.join(first.sent))
                    self.assertEqual(gate.call_args_list, [mock.call(True), mock.call(False)])

    def test_interrupt_while_login_reply_is_pending_keeps_the_authentication_guard(self):
        channel = Channel(b'')
        gate = mock.Mock()
        with mock.patch.object(channel, 'recv', side_effect=host.Busy()), \
                mock.patch.object(protocol, 'connection', return_value=channel) as connect, \
                self.assertRaises(protocol.Unauthorized) as failure:
            protocol.collect(self.authorization, object(), gate, mock.Mock())
        self.assertEqual(failure.exception.reason, 'authentication_uncertain')
        self.assertEqual(len(channel.sent), 1)
        gate.assert_called_once_with(True)
        connect.assert_called_once()

    def test_expired_deadline_before_login_leaves_no_authentication_guard(self):
        channel = Channel(b'')
        gate = mock.Mock()
        with self.assertRaises(TimeoutError):
            protocol.Reader(channel, time.monotonic() - 1).login(CREDENTIALS['operator'], 2, gate)
        gate.assert_not_called()
        self.assertFalse(channel.sent)

    def test_long_download_rechecks_activity_without_waiting_for_next_file(self):
        channel = Channel(transfer('ip.txt', b'x' * 180))
        check = mock.Mock(side_effect=[None, host.Busy()])
        reader = protocol.Reader(channel, time.monotonic() + 30, check)
        reader.allowed = {'ip.txt'}
        with mock.patch.object(protocol.time, 'monotonic', side_effect=range(10000)), self.assertRaises(host.Busy):
            reader.download('ip.txt')
        self.assertEqual(check.call_args_list, [mock.call(channel), mock.call(channel)])
        self.assertTrue(channel.source)

    def test_tables_and_all_type_five_certificates_use_read_commands_only(self):
        operator = b''.join(transfer(filename, TABLES[kind]) for kind, filename in SOURCES.items())
        first = Channel(auth(2) + operator * 2)
        downloads = (transfer('cert_files/backup.pem', self.pem) +
                     transfer('cert_files/primary.pem', self.pem) + transfer('unused.cer', self.der))
        second = Channel(auth(1) + transfer('certlist.txt', CATALOG) + downloads +
                         transfer('certlist.txt', CATALOG))
        with mock.patch.object(protocol, 'connection', side_effect=[first, second]):
            tables, certificates = protocol.collect(self.authorization, object(), mock.Mock(), mock.Mock())
        self.assertEqual(tables, TABLES)
        self.assertEqual(certificates, {'backup.pem': self.pem, 'primary.pem': self.pem, 'unused.cer': self.der})
        for role, channel in [(2, first), (1, second)]:
            self.assertFalse(channel.source)
            credentials = CREDENTIALS['operator' if role == 2 else 'administrator']
            user = credentials['username'].encode()
            digest = hashlib.new('sm3', user + credentials['password'].encode()).hexdigest().upper().encode()
            self.assertEqual(channel.sent[0], frame(12, len(user), user + struct.pack('>i', 64) + digest + bytes([role])))
            self.assertTrue(all(struct.unpack('>i', packet[:4])[0] in (4, 5, 6) for packet in channel.sent[1:]))
            self.assertNotIn(b'admin.pem', b''.join(channel.sent))
            self.assertNotIn(b'device.csr', b''.join(channel.sent))

    def test_empty_tables_and_empty_catalog_are_complete(self):
        with mock.patch.object(protocol, 'connection', side_effect=empty_sessions()):
            data, certificates = protocol.collect(self.authorization, object(), mock.Mock(), mock.Mock())
        self.assertEqual(data, dict.fromkeys(SOURCES, b''))
        self.assertEqual(certificates, {})

    def test_login_rejection_lock_expiry_or_role_mismatch_never_falls_back(self):
        for response in (frame(12, 0, b'\x00'), frame(12, 0, b'\x0260'), frame(12, 1),
                         auth(2, expired=True), auth(2, role_override=1), frame(12, 17, b'\x00')):
            channel = Channel(response)
            with self.subTest(size=len(response)), mock.patch.object(protocol, 'connection', return_value=channel) as connect:
                with self.assertRaises(protocol.Unauthorized):
                    protocol.collect(self.authorization, object(), mock.Mock(), mock.Mock())
                self.assertEqual(connect.call_count, 1)
                self.assertEqual(sum(packet[:4] == b'\0\0\0\x0c' for packet in channel.sent), 1)
                self.assertNotIn(b'ip.txt', b''.join(channel.sent))

    def test_download_rejects_redirect_truncation_and_invalid_blocks(self):
        for response in (transfer('route.txt', b'wrong'), frame(4, 0, b'\x08../x.txt'),
                         frame(4, 0, b'\x06ip.txt') + frame(5, 1453), transfer('ip.txt', b'abc')[:-1],
                         frame(4, 0, b'\x06ip.txt') + frame(5, -1), frame(4, 2)):
            with self.subTest(size=len(response)):
                channel = Channel(response)
                reader = protocol.Reader(channel, time.monotonic() + 3)
                reader.allowed = {'ip.txt'}
                with self.assertRaises((ValueError, OSError)):
                    reader.download('ip.txt')
                self.assertEqual(channel.sent[0], frame(4, 6, b'ip.txt'))
        channel = Channel(b'')
        with self.assertRaises(ValueError):
            protocol.Reader(channel, time.monotonic() + 3).download('device.csr')
        self.assertEqual(channel.sent, [])

    def test_catalog_and_certificates_reject_wrong_type_path_and_hidden_material(self):
        for invalid in (b'/log/../a.cer,5,c', b'/log/private.key,5,c', b'/log/x.cer,6,c',
                        b'/log/MAIN.CER,5,c\n/log/cert_files/main.cer,5,c',
                        b'/log/Mgmt.pem,4,c\n/log/cert_files/mgmt.pem,5,c',
                        b'/log/a.cer,5,c\n/log/cert_files/a.cer,4,c', b'/log/x.pem,5', b'noname'):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                protocol.catalog(invalid)
        for value in (b'', self.pem + b'PRIVATE KEY', b'CERTIFICATE REQUEST', self.der + b'\x00',
                      self.authorization['tls']['client_private_key_pem'].encode(), b'bad'):
            with self.subTest(size=len(value)), self.assertRaises(ValueError):
                protocol.validate_certificate(value)
        with self.assertRaises(ValueError):
            protocol.validate_tables(TABLES, {'primary.pem'})
        with self.assertRaises(ValueError):
            protocol.validate_tables({**TABLES, 'tunnels': b'incomplete,row'}, set())

    def test_catalog_numeric_types_and_pem_whitespace_match_restore_client(self):
        self.assertEqual(protocol.catalog(b'/log/cert_files/GW.CER,05,fixture\r\n/log/other.pem,4,fixture\n'),
                         {'GW.CER': 'cert_files/GW.CER'})
        body = base64.b64encode(self.der)
        protocol.validate_certificate(b'-----BEGIN CERTIFICATE-----\t' + body[:20] + b' \r\n' +
                                      body[20:] + b'-----END CERTIFICATE-----\n')
        with self.assertRaises(ValueError):
            protocol.validate_certificate(self.pem + self.pem)

    def test_table_read_contract_matches_operator_codec(self):
        names = {'primary.pem', 'backup.pem'}
        empty = dict.fromkeys(SOURCES, b'')
        policy = b'1,7,2,10.1.0.1,10.1.0.2,10.2.0.1,10.2.0.2,2,1,0,65535,104,104'
        route = b'route,10.1.0.0/16,255.255.0.0,10.0.0.2,eth6.12'
        for suffix in (b'\n', b',\r\n', b',,\n'):
            protocol.validate_tables({**TABLES, 'policies': policy + suffix}, names)
        protocol.validate_tables({**TABLES, 'routes': route + b',table,100,10.3.0.0/16,255.255.0.0,\n',
                                  'network': b'\xef\xbb\xbf# header\r\n' + TABLES['network']}, names)
        for kind, data in (('network', '站点,6,3,10.0.0.1,255.255.255.0,0,\n'.encode()),
                           ('network', TABLES['network'].replace(b',6,', b',eth6,')),
                           ('network', TABLES['network'] * 2),
                           ('routes', route.replace(b'/16', b'/24')), ('routes', route + b',table,,,,\n'),
                           ('tunnels', TABLES['tunnels'] * 2),
                           ('tunnels', TABLES['tunnels'].replace(b'10240', b'1')),
                           ('policies', policy.replace(b'65535', b'65536')),
                           ('policies', policy.replace(b'10.1.0.2', b'10.1.0.0'))):
            with self.subTest(kind=kind, data=data), self.assertRaises(ValueError):
                protocol.validate_tables({**empty, kind: data}, names)

    def test_changed_between_reads_never_becomes_complete(self):
        before = b''.join(transfer(filename, TABLES[kind]) for kind, filename in SOURCES.items())
        first = Channel(auth(2) + before + transfer('ip.txt', b'changed'))
        with mock.patch.object(protocol, 'connection', return_value=first), \
                self.assertLogs(level='WARNING') as logs, self.assertRaises(ValueError):
            protocol.collect(self.authorization, object(), mock.Mock(), mock.Mock())
        self.assertIn('阶段=业务表复核', ''.join(logs.output))


class HostTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.host = host.Host(self.root, os.getuid())
        self.host.prepare()
        (self.root / 'etc/machine-id').write_text('a' * 32 + '\n')
        self.script = self.root / 'usr/local/libexec/mskdsp-vertical-security'
        self.unit = self.root / 'etc/systemd/system/mskdsp-vertical-security.service'
        self.conf = self.root / 'data/mskdsp/conf'
        for directory in (self.script.parent, self.unit.parent, self.conf):
            directory.mkdir(parents=True, exist_ok=True)
        self.output = self.conf / 'vertical-backup.json'
        self.good = self.root / 'var/lib/mskdsp-vertical-backup/last-good.json'
        self.script.write_bytes(SCRIPT)
        self.unit.write_text('[Service]\n')
        # 固定隔离目录权限，避免运行器的默认 umask 改变权限场景。
        for path in self.root.rglob('*'):
            if path.is_dir():
                path.chmod(0o700 if path in (self.host.state, self.host.auth_dir) else 0o755)
            else:
                path.chmod(0o644)
        busy = mock.patch.object(self.host, 'maintenance_active', return_value=False)
        self.maintenance = busy.start()
        self.addCleanup(busy.stop)

    def test_archive_has_only_read_only_trust_checks_and_collector(self):
        directory = Path(__file__).resolve().parents[1] / 'vertical_backup'
        payload = collector_archive(directory)
        self.assertEqual(payload, collector_archive(directory))
        with zipfile.ZipFile(io.BytesIO(payload)) as archive:
            helper = archive.read('update/lower_update_task.py')
            self.assertIn(b'def verify_root_group(', helper)
            self.assertNotIn(b'class Backend', helper)
            self.assertNotIn(b'def run(self, operation)', helper)
            self.assertIn('vertical_backup/provision.py', archive.namelist())
            self.assertIn('vertical_backup/activity.py', archive.namelist())
            self.assertIn('vertical_backup/verified.py', archive.namelist())
            self.assertIn('vertical_backup/direct.py', archive.namelist())
            self.assertIn(b'sync-direct', archive.read('__main__.py'))
            self.assertTrue(all(name.endswith('.py') for name in archive.namelist()))
        # 仅导入构建产物，不能在 CI 主机安装服务或连接实际装置。
        path = self.root / 'collector.pyz'
        path.write_bytes(payload)
        subprocess.run([sys.executable, '-I', '-c',
                        'import sys; sys.path.insert(0,sys.argv[1]); '
                        'from vertical_backup import service, host, install, verified, direct',
                        str(path)], check=True, timeout=10)

    def test_trusted_system_ancestors_do_not_relax_authorization_or_shared_roots(self):
        parent = self.root / 'usr'
        parent.chmod(0o775)
        with mock.patch.object(host, 'verify_root_group') as verify:
            if parent.stat().st_gid == 0:
                self.assertEqual(self.host.addresses(), ('ready', ADDRESSES))
                verify.assert_called_once()
            else:
                self.assertEqual(self.host.addresses(), ('error', []))
                verify.assert_not_called()
            parent.chmod(0o777)
            self.assertEqual(self.host.addresses(), ('error', []))
            self.conf.chmod(0o775)
            with self.assertRaises(PermissionError):
                self.host.directory(self.conf)

    def test_static_six_addresses_do_not_require_ppp_or_authorization(self):
        with mock.patch.object(protocol, 'connection', side_effect=AssertionError('未授权不能连接装置')):
            result = service.collect_once(self.host)
        self.assertEqual(result['addresses'], ADDRESSES)
        self.assertEqual(result['address_state'], 'ready')
        self.assertEqual(result['device_state'], 'unconfigured')
        self.assertEqual(result['tables'], {})
        self.assertEqual(result['certificates'], [])
        self.assertEqual(json.loads(self.output.read_text()), result)
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o600)
        self.assertFalse(self.good.exists())
        self.assertLessEqual(abs(time.time() - result['captured_at']), 2)
        self.host.auth_dir.rmdir()
        self.assertEqual(service.collect_once(self.host)['device_state'], 'unconfigured')

    def test_incomplete_symlink_unsafe_or_changed_scripts_fail_closed(self):
        for data in (SCRIPT + b"readonly LOCAL_RTU_ADDRESS='1.2.3.4'\n",
                     SCRIPT.replace(b'10.0.0.2', b'$(command)'), SCRIPT.replace(b'MskDSP', b'unknown'),
                     SCRIPT.replace(b'10.0.0.1', b'256.0.0.1'), b'x' * 1048577):
            self.script.write_bytes(data)
            self.assertEqual(self.host.addresses(), ('error', []))
        self.script.unlink()
        self.assertEqual(self.host.addresses(), ('error', []))
        self.script.symlink_to(self.unit)
        self.assertEqual(self.host.addresses(), ('error', []))
        self.script.unlink()
        self.unit.unlink()
        self.assertEqual(self.host.addresses(), ('missing', []))

    def authorize(self, config=None):
        with mock.patch.object(protocol, 'tls_context', return_value=object()):
            self.host.authorize(json.dumps(config or {'version': 1}).encode())

    def test_automatic_provision_is_local_only_idempotent_and_preserves_explicit_revoke(self):
        with mock.patch.object(provision, 'convert', return_value=b'{"version":2}') as convert, \
                mock.patch.object(protocol, 'connection') as connection:
            self.assertEqual(self.host.provision_status(), 'needed')
            self.assertEqual(self.host.provision(b'{"version":2}'), 'prepared')
            self.assertEqual(self.host.credentials(), {'version': 2})
            saved = self.host.authorization.read_bytes()
            self.assertEqual(self.host.authorization.stat().st_mode & 0o777, 0o600)
            self.assertEqual(self.host.provision(b'invalid'), 'existing')
            self.assertEqual(self.host.authorization.read_bytes(), saved)
            self.host.gate(True)
            self.assertEqual(self.host.provision(b'invalid'), 'paused')
            self.assertTrue(self.host.blocked.exists())
            self.host.revoke()
            self.assertIsNone(self.host.credentials())
            install.deploy(self.host, b'update', mock.Mock())
            self.assertEqual(self.host.provision(b'invalid'), 'paused')
            self.assertFalse(self.host.authorization.exists())
            self.assertEqual(list(self.conf.iterdir()), [])
            convert.assert_called_once()
            connection.assert_not_called()

    def test_automatic_preparation_does_not_replace_manual_invalid_or_cross_machine_credentials(self):
        self.authorize()
        saved = self.host.authorization.read_bytes()
        with mock.patch.object(provision, 'convert') as convert:
            self.assertEqual(self.host.provision(b'invalid'), 'existing')
            (self.root / 'etc/machine-id').write_text('b' * 32 + '\n')
            self.assertEqual(self.host.provision(b'invalid'), 'paused')
            self.assertEqual(self.host.authorization.read_bytes(), saved)
            self.host.authorization.write_bytes(b'invalid')
            self.assertEqual(self.host.provision(b'invalid'), 'paused')
            self.assertEqual(self.host.authorization.read_bytes(), b'invalid')
            convert.assert_not_called()

    def test_automatic_preparation_refuses_paused_or_in_use_and_incomplete_payloads(self):
        marker = self.host.auth_dir / 'paused'
        marker.touch()
        self.assertEqual(self.host.provision(b'invalid'), 'paused')
        marker.unlink()
        with self.host.lock(), mock.patch.object(host, 'monotonic', side_effect=[0, 3]), \
                self.assertRaises(BlockingIOError):
            self.host.provision(b'{}')
        for bad in (b'{}', b'{"version":2,"version":2}', b'x' * (host.MAX_AUTH + 1)):
            with self.assertRaises(ValueError):
                self.host.provision(bad)
        self.assertFalse(self.host.authorization.exists())

    def test_first_timer_capture_does_not_prevent_preparation_after_short_local_contention(self):
        with mock.patch.object(host.fcntl, 'flock', side_effect=[BlockingIOError(), None]), \
                mock.patch.object(host, 'sleep') as pause, \
                mock.patch.object(provision, 'convert', return_value=b'{"version":2}') as convert, \
                mock.patch.object(protocol, 'connection') as connect:
            self.assertEqual(self.host.provision(b'{"version":2}'), 'prepared')
            pause.assert_called_once()
            convert.assert_called_once()
            connect.assert_not_called()

    def run_provision(self, payload=b'{"version":2}', subcommand='provision'):
        # 与受信部署端相同的匿名管道，禁止测试进程改变自身资源限制或调用真实服务管理器。
        reader, writer = os.pipe()
        with os.fdopen(writer, 'wb') as output:
            output.write(payload)
        with os.fdopen(reader, 'r') as source, mock.patch.object(sys, 'stdin', source), \
                mock.patch.object(sys, 'stdout', io.StringIO()) as response, \
                mock.patch.object(sys, 'argv', ['collector.pyz', subcommand]), \
                mock.patch.object(command.resource, 'setrlimit'), mock.patch.object(os, 'geteuid', return_value=0), \
                mock.patch.object(host, 'Host', return_value=self.host):
            command.main()
            return response.getvalue()

    def managed_fixture(self):
        self.platform = self.conf / 'platform_access.json'
        self.registration = {'schema_version': 1, 'revision': 1, 'device_id': 'fixture-dsp',
                             'device_token': 'fixture-local-access', 'enabled': False,
                             'ssh_enabled': False, 'ssh_port': 10022}
        host.atomic_write(self.platform, service.encode(self.registration))
        self.managed = {'version': 2, 'tls': {'server_name': 'fixture'},
                        'administrator': {'username': 'fixture1', 'login_digest': 'A' * 64},
                        'operator': {'username': 'fixture2', 'login_digest': 'B' * 64}}
        with mock.patch.object(provision, 'convert', return_value=service.encode(self.managed)):
            self.assertEqual(self.host.provision(b'{}'), 'prepared')
        tls = mock.patch.object(protocol, 'tls_context', return_value=object())
        tls.start()
        self.addCleanup(tls.stop)
        self.verified_at = time.time_ns() // 1_000_000 - 5000
        self.ready = 'MSKDSP_VERIFIED_READY_V1\nfixture-dsp\n'

    def role_state(self, generation=1, admin=1, operator=1):
        def account(name, revision, code):
            return {'revision': abs(revision), 'verified_at_ms': self.verified_at if revision > 0 else 0,
                    'username': name if revision > 0 else '', 'login_digest': code * 64 if revision > 0 else ''}
        return {'device_id': 'fixture-dsp', 'generation': generation,
                'administrator': account('fixture1', admin, 'C'), 'operator': account('fixture2', operator, 'D')}

    def sync_roles(self, state, expected, handshake=True, *, direct=False):
        raw = state if isinstance(state, bytes) else service.encode(state) + b'\n'
        with mock.patch.object(install, 'request_collection') as schedule, \
                mock.patch.object(protocol, 'connection') as connect:
            response = self.run_provision(raw, 'sync-direct' if direct else 'sync-verified')
        ready = 'MSKDSP_DIRECT_READY_V1\nfixture-dsp\n' if direct else self.ready
        self.assertEqual(response, (ready if handshake else '') + expected + '\n')
        schedule.assert_not_called()
        connect.assert_not_called()

    def direct_state(self, role='administrator', serial=1, *, generation=1, base=0, code=None):
        account = self.role_state()[role]
        del account['revision']
        account.update(id=f"{serial * 2 + int(role == 'operator'):032x}", base_revision=base,
                       verified_at_ms=self.verified_at + serial)
        if code:
            account['login_digest'] = code * 64
        return {'device_id': 'fixture-dsp', 'registration_revision': self.registration['revision'],
                'generation': generation, 'administrator': None, 'operator': None, role: account}

    def sync_direct(self, state, expected, handshake=True):
        self.sync_roles(state, expected, handshake, direct=True)

    def test_direct_first_role_is_durable_without_platform_or_fallback_to_deployed_password(self):
        self.managed_fixture()
        self.output.write_bytes(b'previous')
        first = self.direct_state('operator')
        with self.host.lock(), mock.patch.object(host, 'monotonic', side_effect=[0, 3]):
            self.sync_direct(first, 'pending', False)
        with self.assertLogs(level='DEBUG') as logs:
            self.sync_direct(first, 'stored')
            saved = self.host.authorization.stat()
            self.sync_direct(first, 'stored')
            self.assertTrue(os.path.samestat(saved, self.host.authorization.stat()))
            self.assertEqual(stat.S_IMODE(saved.st_mode), 0o600)
            with self.assertRaises(protocol.Unauthorized):
                self.host.credentials()
            self.sync_direct(self.direct_state(), 'applied')
        current = self.host.credentials()
        self.assertEqual(current['administrator']['login_digest'], 'C' * 64)
        self.assertEqual(current['operator']['login_digest'], 'D' * 64)
        self.assertEqual(current['tls'], self.managed['tls'])
        self.assertEqual(self.output.read_bytes(), b'previous')
        self.assertFalse(self.good.exists())
        for value in ('fixture1', 'fixture2', 'C' * 64, 'D' * 64, first['operator']['id']):
            self.assertNotIn(value, ''.join(logs.output))
        self.assertNotIn(self.registration['device_token'].encode(), self.host.authorization.read_bytes())

    def test_direct_resume_requires_new_logins_after_each_pause_and_waits_for_foreground_exit(self):
        self.managed_fixture()
        def read_only(_config, _context, gate, _check):
            gate(True)
            gate(False)
            return TABLES, {}
        for serial, reason in enumerate(('authentication_failed', 'credentials_rejected'), start=1):
            self.host.gate(True, reason)
            marker = self.host.blocked
            # 模拟 DSP 时钟偏慢。上一轮登录时间也晚于本次标记，不能只看毫秒时间。
            at = (self.verified_at - 1000) * 1_000_000
            os.utime(marker, ns=(at, at))
            original = marker.stat()
            if serial == 1:
                # 原有自动资料无 verified，更新收包程序不能重装身份或删除旧版暂停。
                before = self.host.authorization.read_bytes()
                self.assertNotIn('verified', json.loads(before))
                install.deploy(self.host, b'update', mock.Mock())
                self.assertEqual(self.host.authorization.read_bytes(), before)
                self.assertTrue(os.path.samestat(original, marker.stat()))
            with mock.patch.object(protocol, 'collect', side_effect=read_only) as collect:
                if serial > 1:
                    self.sync_direct(self.direct_state('operator', serial - 1), 'stored')
                self.sync_direct(self.direct_state(serial=serial), 'stored')
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                with self.maintenance_file('lock').open('rb') as foreground:
                    fcntl.flock(foreground, fcntl.LOCK_SH | fcntl.LOCK_NB)
                    self.sync_direct(self.direct_state('operator', serial), 'applied')
                    self.assertEqual(service.collect_once(self.host)['device_state'], 'busy')
                    self.assertTrue(os.path.samestat(original, marker.stat()))
                    collect.assert_not_called()
                self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
                self.assertFalse(marker.exists())
                collect.assert_called_once()

    def test_direct_rejection_is_not_cleared_by_same_login_platform_echo_or_repeat(self):
        self.managed_fixture()
        first = self.direct_state()
        second = self.direct_state('operator')
        self.sync_direct(first, 'stored')
        self.sync_direct(second, 'applied')
        with mock.patch.object(protocol, 'collect', side_effect=protocol.CredentialsRejected()) as collect:
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            at = (self.verified_at - 1000) * 1_000_000
            os.utime(self.host.blocked, ns=(at, at))
            self.sync_direct(first, 'stored')
            self.sync_direct(second, 'stored')
            # 后到的两条平台回执，分别为平台截短的时间和原始时间。
            echo = self.role_state()
            echo['operator']['verified_at_ms'] += 1
            self.sync_roles(echo, 'pending')
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            collect.assert_called_once()
        self.sync_direct(self.direct_state(serial=2, base=1), 'stored')
        self.sync_direct(self.direct_state('operator', 2, base=1), 'applied')

    def test_direct_platform_first_or_missing_ack_does_not_undo_a_newer_login(self):
        self.managed_fixture()
        self.host.gate(True, 'authentication_failed')
        at = (self.verified_at - 1000) * 1_000_000
        os.utime(self.host.blocked, ns=(at, at))
        first = self.role_state(operator=0)
        first['administrator']['verified_at_ms'] += 1
        self.sync_roles(first, 'pending')
        self.sync_direct(self.direct_state(), 'stored')
        # 同一角色再次成功登录，即使平台未应答也立即使用最新直连认证值。
        changed = self.direct_state(serial=2, base=1, code='E')
        self.sync_direct(changed, 'stored')
        self.sync_roles(first, 'pending')
        self.sync_direct(self.direct_state('operator', 3), 'applied')
        self.assertEqual(self.host.credentials()['administrator']['login_digest'], 'E' * 64)
        delayed = self.role_state(admin=2)
        delayed['administrator'].update(verified_at_ms=self.verified_at + 1, login_digest='E' * 64)
        delayed['operator']['verified_at_ms'] += 3
        self.sync_roles(delayed, 'applied')
        self.sync_direct(changed, 'applied')
        self.sync_direct(self.direct_state(), 'stale')
        self.assertEqual(self.host.credentials()['administrator']['login_digest'], 'E' * 64)
        self.assertEqual(self.host.credentials()['operator']['login_digest'], 'D' * 64)

    def test_direct_waits_for_both_times_and_rejects_login_at_the_pause_boundary(self):
        self.managed_fixture()
        self.host.gate(True, 'credentials_rejected')
        at = (self.verified_at + 1) * 1_000_000
        os.utime(self.host.blocked, ns=(at, at))
        first = self.direct_state()
        first['operator'] = self.direct_state('operator', 2)['operator']
        self.sync_direct(first, 'stored')
        with self.assertRaises(protocol.Unauthorized):
            self.host.credentials()
        with mock.patch.object(verified.time, 'time_ns', return_value=at + 1_000_000) as clock:
            updated = self.direct_state(serial=300_002)
            self.sync_direct(updated, 'stored')
            clock.return_value += 300_000 * 1_000_000 - 1
            with self.assertRaises(protocol.Unauthorized):
                self.host.credentials()
            clock.return_value += 1
            self.assertEqual(self.host.credentials()['operator']['login_digest'], 'D' * 64)
            self.sync_direct(updated, 'applied')

    def test_direct_platform_watermarks_and_reset_remain_independent(self):
        self.managed_fixture()
        self.sync_roles(self.role_state(admin=4, operator=4), 'applied')
        self.sync_direct(self.direct_state(serial=20, code='E'), 'applied')
        late = self.role_state(admin=5, operator=4)
        late['administrator']['verified_at_ms'] += 5
        self.sync_roles(late, 'applied')
        self.assertEqual(self.host.credentials()['administrator']['login_digest'], 'E' * 64)
        self.sync_roles(self.role_state(admin=-6, operator=4), 'pending')
        self.sync_direct(self.direct_state(serial=25, base=5), 'stale')
        with self.assertRaises(protocol.Unauthorized):
            self.host.credentials()
        self.sync_direct(self.direct_state(serial=30, base=6), 'applied')
        newer = self.role_state(admin=7, operator=4)
        newer['administrator'].update(verified_at_ms=self.verified_at + 40, login_digest='F' * 64)
        self.sync_roles(newer, 'applied')
        self.assertEqual(self.host.credentials()['administrator']['login_digest'], 'F' * 64)
        self.sync_direct(self.direct_state(serial=30, base=6), 'stale')
        reset = self.role_state(generation=2, admin=0, operator=0)
        self.sync_roles(reset, 'disabled')
        self.sync_direct(self.direct_state(serial=50, base=7), 'stale')
        self.sync_direct(self.direct_state(serial=60, generation=2), 'stored')
        with self.assertRaises(protocol.Unauthorized):
            self.host.credentials()
        self.sync_direct(self.direct_state('operator', 70, generation=2), 'applied')
        self.sync_roles(reset, 'stale')
        self.assertEqual(self.host.credentials()['operator']['login_digest'], 'D' * 64)

    def test_direct_uses_exact_ssh_target_and_rechecks_before_writing(self):
        self.managed_fixture()
        original = self.host.authorization.read_bytes()
        first = self.direct_state()
        stream = mock.Mock()
        def replace_registration(_limit):
            self.assertEqual(response.getvalue(), 'MSKDSP_DIRECT_READY_V1\nfixture-dsp\n')
            with self.host.lock():
                host.atomic_write(self.platform, service.encode(self.registration))
            return service.encode(first) + b'\n'
        with mock.patch.object(sys, 'stdout', io.StringIO()) as response:
            stream.read.side_effect = replace_registration
            self.assertEqual(verified.receive(self.host, stream, direct_mode=True), 'stale')
        self.assertEqual(self.host.authorization.read_bytes(), original)
        with mock.patch.object(verified, 'atomic_write'):
            self.sync_direct(first, 'stale')
        self.sync_direct(first, 'stored')
        self.sync_direct(self.direct_state('operator'), 'applied')
        self.registration.update(device_token='another-binding', revision=2)
        host.atomic_write(self.platform, service.encode(self.registration))
        self.sync_direct(first, 'stale')
        self.sync_direct(self.direct_state(serial=2), 'stored')
        with self.assertRaises(protocol.Unauthorized):
            self.host.credentials()
        self.sync_direct(self.direct_state('operator', 2), 'applied')

    def test_direct_rejects_ambiguous_messages_and_preserves_all_protected_pauses(self):
        self.managed_fixture()
        state = self.direct_state()
        self.sync_direct(state, 'stored')
        saved = self.host.authorization.read_bytes()
        raw = service.encode(state)
        for packet in (dict(state, administrator=None), dict(state, device_id='other'), dict(state, generation=True),
                       dict(state, registration_revision=True), dict(state, registration_revision=2),
                       dict(state, operator=state['administrator']), dict(state, extra=True), raw, raw + b'\n{}\n',
                       b'{"device_id":"dup",' + raw[1:] + b'\n', self.direct_state(serial=0)):
            self.sync_direct(packet, 'stale')
        for field, value in (('id', 'A' * 32), ('id', 'b' * 31), ('login_digest', 'a' * 64), ('username', 'wrong'),
                             ('base_revision', True), ('base_revision', 2**64), ('base_revision', 1),
                             ('verified_at_ms', 0),
                             ('verified_at_ms', time.time_ns() // 1_000_000 + 600_000), ('login_digest', 'E' * 64)):
            self.sync_direct(dict(state, administrator={**state['administrator'], field: value}), 'stale')
        for reason in set(host.BLOCK_REASONS) - {'credentials_rejected', 'authentication_failed'}:
            self.host.gate(True, reason)
            self.sync_direct(state, 'paused', False)
        self.host.gate(False)
        pause = self.host.auth_dir / 'paused'
        pause.touch()
        self.sync_direct(state, 'paused', False)
        self.assertEqual(self.host.authorization.read_bytes(), saved)
        pause.unlink()
        self.authorize()
        self.sync_direct(state, 'paused', False)
        self.host.revoke()
        self.sync_direct(state, 'paused', False)

    def test_verified_sync_binds_first_role_and_changes_neither_snapshot_nor_tls(self):
        self.managed_fixture()
        self.output.write_bytes(b'previous')
        with self.assertLogs(level='DEBUG') as logs:
            self.sync_roles(self.role_state(operator=0), 'pending')
            first = self.host.credentials()
            self.assertEqual(first['operator'], self.managed['operator'])
            self.assertEqual(first['administrator']['login_digest'], 'C' * 64)
            self.sync_roles(self.role_state(), 'applied')
            saved = self.host.authorization.stat()
            self.sync_roles(self.role_state(), 'applied')
        self.assertTrue(os.path.samestat(saved, self.host.authorization.stat()))
        self.assertEqual(stat.S_IMODE(saved.st_mode), 0o600)
        current = self.host.credentials()
        self.assertEqual(current['operator']['login_digest'], 'D' * 64)
        self.assertEqual(current['tls'], self.managed['tls'])
        self.assertEqual(self.output.read_bytes(), b'previous')
        self.assertFalse(self.good.exists())
        for value in ('fixture1', 'fixture2', 'C' * 64, 'D' * 64):
            self.assertNotIn(value, ''.join(logs.output))

    def test_verified_sync_rejects_role_mismatch_replays_malformed_input_and_cross_device(self):
        self.managed_fixture()
        current = self.role_state(admin=2, operator=2)
        self.sync_roles(current, 'applied')
        saved = self.host.authorization.read_bytes()
        changed = self.role_state(admin=2, operator=2)
        changed['operator']['login_digest'] = 'E' * 64
        later = self.role_state(admin=3, operator=3)
        raw = service.encode(later)
        for packet in (self.role_state(admin=1, operator=3), self.role_state(admin=3, operator=0), changed,
                       dict(later, administrator=later['operator']), dict(later, device_id='other'),
                       dict(later, generation=True), dict(later, generation=0), dict(later, generation=2**64),
                       dict(later, unexpected=True), raw, raw + b'\n{}\n', b'{"device_id":"dup",' + raw[1:] + b'\n'):
            self.sync_roles(packet, 'stale')
        for field, value in (('revision', True), ('revision', 2**64), ('revision', 0), ('verified_at_ms', 0),
                             ('verified_at_ms', -1), ('login_digest', 'c' * 64), ('username', 'wrong')):
            packet = self.role_state(admin=3, operator=3)
            packet['administrator'][field] = value
            self.sync_roles(packet, 'stale')
        host.atomic_write(self.platform, service.encode(dict(self.registration, device_id='new-dsp')))
        self.sync_roles(later, 'stale', False)
        with self.assertRaises(protocol.Unauthorized):
            self.host.credentials()
        self.assertEqual(self.host.authorization.read_bytes(), saved)

    def test_verified_handshake_precedes_read_and_rechecks_registration_under_lock(self):
        self.managed_fixture()
        saved = self.host.authorization.read_bytes()
        stream = mock.Mock()
        with mock.patch.object(sys, 'stdout', io.StringIO()) as response:
            def change_target(_limit):
                self.assertEqual(response.getvalue(), self.ready)
                with self.host.lock():
                    host.atomic_write(self.platform, service.encode(dict(self.registration, device_id='other')))
                return service.encode(self.role_state()) + b'\n'
            stream.read.side_effect = change_target
            self.assertEqual(verified.receive(self.host, stream), 'stale')
            stream.read.assert_called_once()
            self.assertEqual(response.getvalue(), self.ready)
        self.assertEqual(self.host.authorization.read_bytes(), saved)
        self.platform.chmod(0o644)
        self.sync_roles(self.role_state(), 'stale', False)

    def test_verified_sync_waits_no_longer_than_lock_budget_and_rechecks_before_publish(self):
        self.managed_fixture()
        saved = self.host.authorization.read_bytes()
        with self.host.lock(), mock.patch.object(host, 'monotonic', side_effect=[0, 3]):
            self.sync_roles(self.role_state(), 'pending', False)
        with mock.patch.object(sys, 'stdout', io.StringIO()):
            stream = io.BytesIO(b' ' * verified.MAX_PACKET + service.encode(self.role_state()) + b'\n')
            self.assertEqual(verified.receive(self.host, stream), 'stale')
            self.assertEqual(stream.tell(), verified.MAX_PACKET + 1)

        def late_pause(path, payload, **options):
            host.atomic_write(self.host.auth_dir / 'paused', b'1\n')
            host.atomic_write(path, payload, **options)
        with mock.patch.object(verified, 'atomic_write', side_effect=late_pause):
            self.sync_roles(self.role_state(), 'paused')
        self.assertTrue((self.host.auth_dir / 'paused').exists())
        self.assertEqual(self.host.authorization.read_bytes(), saved)
        self.assertFalse(list(self.host.auth_dir.glob('.*tmp*')))

    def test_verified_rechecks_same_id_revision_and_file_even_with_identical_contents(self):
        self.managed_fixture()
        saved = self.host.authorization.read_bytes()
        for replace_contents in (False, True):
            def update_registration(_limit):
                with self.host.lock():
                    if not replace_contents:
                        self.registration['revision'] += 1
                    host.atomic_write(self.platform, service.encode(self.registration))
                return service.encode(self.role_state()) + b'\n'
            with mock.patch.object(sys, 'stdout', io.StringIO()) as output:
                stream = mock.Mock()
                stream.read.side_effect = update_registration
                self.assertEqual(verified.receive(self.host, stream), 'stale')
                self.assertEqual(output.getvalue(), self.ready)
            self.assertEqual(self.host.authorization.read_bytes(), saved)

        def late_registration(path, payload, **options):
            host.atomic_write(self.platform, service.encode(self.registration))
            host.atomic_write(path, payload, **options)
        with mock.patch.object(verified, 'atomic_write', side_effect=late_registration):
            self.sync_roles(self.role_state(), 'stale')
        self.assertEqual(self.host.authorization.read_bytes(), saved)

    def test_verified_same_automatic_material_redeployed_during_handshake_is_a_new_target(self):
        self.managed_fixture()
        saved = self.host.authorization.read_bytes()
        def reprovision(_limit):
            self.host.revoke()
            self.host.revoked.unlink()
            with mock.patch.object(provision, 'convert', return_value=service.encode(self.managed)):
                self.assertEqual(self.host.provision(b'{}'), 'prepared')
            return service.encode(self.role_state()) + b'\n'
        stream = mock.Mock()
        stream.read.side_effect = reprovision
        with mock.patch.object(sys, 'stdout', io.StringIO()) as output:
            self.assertEqual(verified.receive(self.host, stream), 'stale')
            self.assertEqual(output.getvalue(), self.ready)
            stream.read.assert_called_once()
        self.assertFalse(self.host.revoked.exists())
        self.assertEqual(self.host.authorization.read_bytes(), saved)

    def test_verified_disabled_access_still_requires_local_identity_and_current_token(self):
        self.managed_fixture()
        state = self.role_state()
        self.sync_roles(state, 'applied')
        self.assertNotIn(self.registration['device_token'].encode(), self.host.authorization.read_bytes())
        for serial, token in enumerate(('', 'fixture-replaced-access'), start=2):
            host.atomic_write(self.platform, service.encode(dict(self.registration, device_token=token, revision=serial)))
            with mock.patch.object(protocol, 'collect') as collect:
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                collect.assert_not_called()
            if not token:
                self.sync_roles(state, 'pending', False)
        self.sync_roles(state, 'applied')
        self.assertEqual(self.host.credentials()['operator']['login_digest'], 'D' * 64)
        self.sync_roles(self.role_state(operator=-2), 'pending')
        host.atomic_write(self.platform, service.encode(self.registration))
        self.sync_roles(state, 'stale')
        with self.assertRaises(protocol.Unauthorized):
            self.host.credentials()
        for change in ({'revision': 0}, {'enabled': 1}, {'ssh_enabled': None}, {'ssh_port': 0},
                       {'ssh_port': 65536}, {'device_token': 'bad token'}, {'network_config': {}}):
            host.atomic_write(self.platform, service.encode(dict(self.registration, **change)))
            self.sync_roles(state, 'stale', False)

    def test_verified_slight_clock_skew_waits_until_both_times_then_observes_maintenance(self):
        self.managed_fixture()
        self.host.gate(True, 'credentials_rejected')
        at = (self.verified_at - 1000) * 1_000_000
        os.utime(self.host.blocked, ns=(at, at))
        state = self.role_state()
        state['operator']['verified_at_ms'] += 300_000
        def read_only(_config, _context, gate, _check):
            gate(True)
            gate(False)
            return TABLES, {}
        with mock.patch.object(verified.time, 'time_ns', return_value=self.verified_at * 1_000_000) as clock, \
                mock.patch.object(protocol, 'collect', side_effect=read_only) as collect:
            self.sync_roles(state, 'pending')
            saved = self.host.authorization.stat()
            clock.return_value += 300_000 * 1_000_000 - 1
            self.sync_roles(state, 'pending')
            self.assertTrue(os.path.samestat(saved, self.host.authorization.stat()))
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            clock.return_value += 1
            self.maintenance.return_value = True
            self.assertEqual(service.collect_once(self.host)['device_state'], 'busy')
            self.assertTrue(self.host.blocked.exists())
            collect.assert_not_called()
            self.maintenance.return_value = False
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
            self.assertFalse(self.host.blocked.exists())
            collect.assert_called_once()

    def test_verified_clock_behind_cannot_reuse_a_role_from_before_rejection(self):
        self.managed_fixture()
        self.sync_roles(self.role_state(admin=5, operator=5), 'applied')
        self.host.gate(True, 'credentials_rejected')
        at = (self.verified_at - 1000) * 1_000_000
        os.utime(self.host.blocked, ns=(at, at))
        self.sync_roles(self.role_state(admin=5, operator=6), 'pending')
        with mock.patch.object(protocol, 'collect') as collect:
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            collect.assert_not_called()
        self.sync_roles(self.role_state(admin=6, operator=6), 'applied')
        self.assertEqual(self.host.credentials()['operator']['login_digest'], 'D' * 64)
        self.host.gate(True, 'authentication_failed')
        os.utime(self.host.blocked, ns=(at, at))
        self.sync_roles(self.role_state(admin=7, operator=6), 'pending')
        self.sync_roles(self.role_state(generation=2), 'applied')
        self.assertEqual(self.host.credentials()['administrator']['login_digest'], 'C' * 64)

    def test_verified_far_future_does_not_poison_revision_or_keep_replaced_accounts_live(self):
        self.managed_fixture()
        with mock.patch.object(verified.time, 'time_ns', return_value=self.verified_at * 1_000_000):
            self.sync_roles(self.role_state(), 'applied')
            before = self.host.authorization.read_bytes()
            bad = self.role_state(admin=100, operator=100)
            bad['administrator'].update(verified_at_ms=self.verified_at + 300_001, login_digest='E' * 64)
            self.sync_roles(bad, 'stale')
            malformed_clear = self.role_state(admin=-(2**64 - 1))
            malformed_clear['administrator']['verified_at_ms'] = -1
            self.sync_roles(malformed_clear, 'stale')
            self.assertEqual(self.host.authorization.read_bytes(), before)
            slightly_ahead = self.role_state(admin=2, operator=2)
            slightly_ahead['administrator']['verified_at_ms'] += 500
            self.sync_roles(slightly_ahead, 'pending')
            with self.assertRaises(protocol.Unauthorized):
                self.host.credentials()
            self.sync_roles(self.role_state(admin=2, operator=2), 'stale')
            self.sync_roles(self.role_state(admin=3, operator=2), 'applied')
            bad['generation'] = 2
            self.sync_roles(bad, 'pending')
            self.assertNotIn(b'E' * 64, self.host.authorization.read_bytes())
            with self.assertRaises(protocol.Unauthorized):
                self.host.credentials()
            self.sync_roles(self.role_state(generation=2), 'applied')
            revoked = self.role_state(generation=2, admin=-2, operator=100)
            revoked['operator']['verified_at_ms'] = -1
            self.sync_roles(revoked, 'pending')
            self.sync_roles(self.role_state(generation=2), 'stale')
            with self.assertRaises(protocol.Unauthorized):
                self.host.credentials()
            self.sync_roles(self.role_state(generation=2, admin=3, operator=2), 'applied')

    def test_verified_resume_is_bound_to_one_exact_pause_file(self):
        self.managed_fixture()
        self.host.gate(True, 'credentials_rejected')
        at = (self.verified_at - 1000) * 1_000_000
        os.utime(self.host.blocked, ns=(at, at))
        state = self.role_state()
        self.sync_roles(state, 'applied')
        self.host.gate(True, 'credentials_rejected')
        os.utime(self.host.blocked, ns=(at, at))
        self.sync_roles(state, 'pending')
        with mock.patch.object(protocol, 'collect') as collect:
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            collect.assert_not_called()

    def test_verified_invalidation_and_replacement_never_reuse_old_accounts(self):
        self.managed_fixture()
        self.sync_roles(self.role_state(), 'applied')
        with mock.patch.object(protocol, 'collect') as collect:
            self.sync_roles(self.role_state(admin=-2), 'pending')
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            reset = self.role_state(generation=2, admin=0, operator=0)
            with mock.patch.object(verified, 'atomic_write'):
                self.sync_roles(reset, 'stale')
            self.sync_roles(reset, 'disabled')
            self.sync_roles(reset, 'disabled')
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            self.sync_roles(self.role_state(generation=2, operator=0), 'pending')
            self.sync_roles(self.role_state(admin=10, operator=10), 'stale')
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            collect.assert_not_called()
        self.sync_roles(self.role_state(generation=2), 'applied')
        with mock.patch.object(protocol, 'collect', return_value=(TABLES, {})) as collect:
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
            collect.assert_called_once()
            self.assertEqual(collect.call_args.args[0]['administrator']['login_digest'], 'C' * 64)

    def test_verified_sync_preserves_manual_missing_revoke_machine_and_pause(self):
        self.managed_fixture()
        state = self.role_state()
        saved = self.host.authorization.read_bytes()
        pause = self.host.auth_dir / 'paused'
        pause.touch()
        self.sync_roles(state, 'paused', False)
        self.assertTrue(pause.exists())
        pause.unlink()
        machine = self.root / 'etc/machine-id'
        machine.write_text('b' * 32)
        self.sync_roles(state, 'stale', False)
        machine.write_text('a' * 32)
        self.assertEqual(self.host.authorization.read_bytes(), saved)
        self.authorize()
        manual = self.host.authorization.read_bytes()
        self.sync_roles(state, 'paused', False)
        self.assertEqual(self.host.authorization.read_bytes(), manual)
        self.host.revoke()
        self.sync_roles(state, 'paused', False)
        self.assertTrue(self.host.revoked.exists())
        self.host.revoked.unlink()
        self.sync_roles(state, 'pending', False)
        self.assertFalse(self.host.authorization.exists())

    def test_verified_sync_does_not_treat_unknown_unsafe_or_future_markers_as_legacy(self):
        self.managed_fixture()
        saved = self.host.authorization.read_bytes()
        marker = self.host.blocked
        for reason in set(host.BLOCK_REASONS) - {'credentials_rejected', 'authentication_failed'}:
            self.host.gate(True, reason)
            self.sync_roles(self.role_state(), 'paused', False)
            self.assertEqual(self.host.block_reason(), reason)
        for raw in (b'unknown\n', b'', b'authentication_failed\nextra\n'):
            host.atomic_write(marker, raw)
            self.sync_roles(self.role_state(), 'paused', False)
            self.assertEqual(marker.read_bytes(), raw)
        self.host.gate(True, 'authentication_failed')
        marker.chmod(0o644)
        self.sync_roles(self.role_state(), 'paused', False)
        marker.chmod(0o600)
        future = time.time_ns() + 86_400_000_000_000
        os.utime(marker, ns=(future, future))
        self.sync_roles(self.role_state(), 'paused', False)
        self.assertEqual(self.host.authorization.read_bytes(), saved)

    def test_verified_resume_needs_both_roles_after_exact_marker_and_foreground_exit(self):
        self.managed_fixture()
        for index, reason in enumerate(('credentials_rejected', 'authentication_failed')):
            self.verified_at += 1000
            self.host.gate(True, reason)
            marker = self.host.blocked
            paused_at = (self.verified_at - 1000) * 1_000_000
            os.utime(marker, ns=(paused_at, paused_at))
            before = marker.stat()
            rev = 3 * index + 1
            partial = self.role_state(admin=rev, operator=rev)
            partial['operator']['verified_at_ms'] = paused_at // 1_000_000
            self.sync_roles(partial, 'pending')
            with mock.patch.object(protocol, 'collect', side_effect=protocol.CredentialsRejected()) as collect:
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                full = self.role_state(admin=rev, operator=rev + 1)
                with self.maintenance_file('lock').open('rb') as foreground:
                    fcntl.flock(foreground, fcntl.LOCK_SH | fcntl.LOCK_NB)
                    self.sync_roles(full, 'applied')
                    self.assertEqual(service.collect_once(self.host)['device_state'], 'busy')
                    self.assertTrue(os.path.samestat(before, marker.stat()))
                    collect.assert_not_called()
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                self.sync_roles(full, 'pending')
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                collect.assert_called_once()
            self.assertEqual(self.host.block_reason(), 'credentials_rejected')

    def test_only_new_provision_requests_one_detached_collection_after_unlock(self):
        scheduled = []

        def schedule(*args, **kwargs):
            with self.host.lock():
                scheduled.append(self.host.provision_status())
            return subprocess.CompletedProcess(args, 0)

        with mock.patch.object(provision, 'convert', return_value=b'{"version":2}'), \
                mock.patch.object(subprocess, 'run', side_effect=schedule) as run, \
                mock.patch.object(protocol, 'connection') as connect:
            self.assertEqual(self.run_provision(), 'MSKDSP_COLLECTOR_READY_V1\nprepared\n')
            self.assertEqual(self.run_provision(), 'existing\n')
            self.host.gate(True)
            self.assertEqual(self.run_provision(), 'paused\n')
            self.assertEqual(scheduled, ['existing'])
            run.assert_called_once()
            args, options = run.call_args
            self.assertEqual(args[0], ['/usr/bin/systemctl', '--no-block', 'start', install.NAME + '.service'])
            self.assertLessEqual(options['timeout'], 2)
            self.assertTrue(options['check'])
            self.assertTrue(options.get('close_fds', True))
            for stream in ('stdin', 'stdout', 'stderr'):
                self.assertEqual(options[stream], subprocess.DEVNULL)
            connect.assert_not_called()

    def test_scheduling_failure_never_changes_provision_reply_or_repeats(self):
        for failure in (OSError('内部敏感测试文字'), RuntimeError('内部敏感测试文字'),
                        subprocess.TimeoutExpired('内部敏感测试文字', 2),
                        subprocess.CalledProcessError(1, '内部敏感测试文字')):
            with self.subTest(error=type(failure)), \
                    mock.patch.object(provision, 'convert', return_value=b'{"version":2}'), \
                    mock.patch.object(subprocess, 'run', side_effect=failure) as run, \
                    self.assertLogs(level='WARNING') as logs:
                self.assertEqual(self.run_provision(), 'MSKDSP_COLLECTOR_READY_V1\nprepared\n')
                self.assertEqual(self.run_provision(), 'existing\n')
                run.assert_called_once()
            self.assertNotIn('内部敏感测试文字', ''.join(logs.output))
            self.host.authorization.unlink()

    def test_late_manual_profile_is_never_overwritten_at_publication(self):
        path = self.host.authorization
        def late_file(source, target):
            self.assertEqual(target, path)
            path.write_bytes(b'local-profile')
            path.chmod(0o600)
            raise FileExistsError()
        with mock.patch.object(host.os, 'link', side_effect=late_file), \
                mock.patch.object(provision, 'convert', return_value=b'{"version":2}'):
            self.assertEqual(self.host.provision(b'{"version":2}'), 'paused')
        self.assertEqual(path.read_bytes(), b'local-profile')
        self.assertEqual(list(self.host.auth_dir.iterdir()), [path])

    def test_published_result_is_stable_private_and_failure_keeps_last_good(self):
        self.authorize()
        with mock.patch.object(protocol, 'tls_context', return_value=object()), \
             mock.patch.object(protocol, 'collect', return_value=(TABLES, {'z.cer': b'z', 'a.cer': b'a'})):
            result = service.collect_once(self.host)
        self.assertEqual(result['device_state'], 'ready')
        self.assertEqual(list(result['tables']), list(SOURCES))
        self.assertEqual(base64.b64decode(result['tables']['network']), TABLES['network'])
        self.assertEqual([c['name'] for c in result['certificates']], ['a.cer', 'z.cer'])
        self.assertEqual(json.loads(self.good.read_text()), result)
        with mock.patch.object(protocol, 'tls_context', return_value=object()), \
             mock.patch.object(protocol, 'collect', side_effect=TimeoutError('模拟超时')):
            current = service.collect_once(self.host)
        self.assertEqual(current['device_state'], 'unavailable')
        self.assertEqual(json.loads(self.good.read_text()), result)
        self.assertEqual(json.loads(self.output.read_text())['tables'], {})
        self.assertEqual(self.good.stat().st_mode & 0o777, 0o600)
        self.assertFalse(list(self.conf.glob('.*tmp*')))

    def test_only_the_pending_snapshot_inode_receives_a_known_diagnostic_before_publication(self):
        annotations = []

        def annotate(descriptor, key, value):
            annotations.append((os.fstat(descriptor), key, value, self.output.stat()))

        reasons = ('tls_certificate_failed', 'tls_handshake_failed', 'credentials_rejected', 'account_locked',
                   'authentication_uncertain', 'license_required', 'password_expired')
        with mock.patch.object(os, 'setxattr', side_effect=annotate, create=True) as write, \
                mock.patch.object(protocol, 'tls_context'), mock.patch.object(protocol, 'collect', return_value=(TABLES, {})):
            self.authorize()
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
            good = self.good.read_bytes()
            write.assert_not_called()
            for reason in reasons:
                with self.subTest(reason=reason):
                    previous = self.output.stat()
                    self.host.gate(True, reason)
                    result = service.collect_once(self.host)
                    self.assertEqual(result['device_state'], 'unauthorized')
                    write.assert_called_once()
                    written, name, value, visible = annotations.pop()
                    self.assertTrue(os.path.samestat(previous, visible))
                    self.assertFalse(os.path.samestat(previous, written))
                    self.assertTrue(os.path.samestat(written, self.output.stat()))
                    self.assertEqual((name, value), ('user.mskdsp.vertical_reason', reason.encode('ascii')))
                    self.assertNotIn(value, self.output.read_bytes())
                    self.assertEqual(json.loads(self.output.read_text()), result)
                    self.assertEqual(self.good.read_bytes(), good)
                    write.reset_mock()
            self.host.gate(False)
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
            write.assert_not_called()

    def test_unknown_unreadable_and_obsolete_diagnostics_are_never_published(self):
        self.host.gate(True, 'authentication_failed')
        with mock.patch.object(os, 'setxattr', create=True) as write:
            for marker in (b'authentication_failed\n', b'unknown\n', b'account_locked\nextra', b'\xff',
                           b' credentials_rejected\n', b'password_expired\n\n'):
                with self.subTest(marker=marker):
                    self.host.blocked.write_bytes(marker)
                    self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            self.host.gate(True, 'account_locked')
            with mock.patch.object(self.host, 'block_reason', side_effect=OSError('模拟本机读取失败')):
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            with mock.patch.object(self.host, 'addresses', side_effect=[('ready', ADDRESSES), ('error', [])]):
                self.assertEqual(service.collect_once(self.host)['device_state'], 'error')
            write.assert_not_called()

    def test_unsupported_diagnostic_attribute_does_not_prevent_snapshot_publication(self):
        self.host.gate(True, 'license_required')
        with mock.patch.object(os, 'setxattr', create=True, side_effect=OSError(errno.ENOTSUP, '不支持扩展属性')) as write:
            result = service.collect_once(self.host)
        write.assert_called_once()
        self.assertEqual(result['device_state'], 'unauthorized')
        self.assertEqual(result['addresses'], ADDRESSES)
        self.assertEqual(json.loads(self.output.read_text()), result)
        self.assertNotIn(b'license_required', self.output.read_bytes())
        self.assertFalse(self.good.exists())
        self.assertEqual(self.host.block_reason(), 'license_required')

    def test_rejected_credential_does_not_repeat_until_reauthorized(self):
        self.authorize()
        def rejected(config, context, gate, check):
            gate(True)
            raise protocol.Unauthorized()
        with mock.patch.object(protocol, 'tls_context', return_value=object()), \
             mock.patch.object(protocol, 'collect', side_effect=rejected) as collect:
            for _ in range(2):
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            self.assertEqual(collect.call_count, 1)
            self.authorize()
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            self.assertEqual(collect.call_count, 2)
        self.host.revoke()
        self.assertEqual(service.collect_once(self.host)['device_state'], 'unconfigured')

    def test_license_and_expired_password_suspend_login_without_device_writes(self):
        for response, reason in ((frame(12, 1), 'license_required'), (auth(2, expired=True), 'password_expired'),
                                 (frame(12, 0, b'\x00'), 'credentials_rejected'),
                                 (frame(12, 0, b'\x0260'), 'account_locked'),
                                 (frame(12, 0, b'\x02xx'), 'account_locked'),
                                 (frame(12, 0, b'\x80'), 'authentication_uncertain'),
                                 (frame(12, 0, b'\x026'), 'authentication_uncertain'),
                                 (frame(12, 17, b'\x00'), 'authentication_uncertain'),
                                 (frame(12, 99), 'authentication_uncertain')):
            self.authorize({'version': 1, **CREDENTIALS, 'tls': {}})
            channel = Channel(response)
            with self.subTest(reason=reason), mock.patch.object(protocol, 'tls_context', return_value=object()), \
                    mock.patch.object(protocol, 'connection', return_value=channel) as connect:
                for _ in range(2):
                    result = service.collect_once(self.host)
                    self.assertEqual(result['device_state'], 'unauthorized')
                    self.assertEqual(result['addresses'], ADDRESSES)
                    self.assertEqual((result['tables'], result['certificates']), ({}, []))
                self.assertEqual(self.host.block_reason(), reason)
                self.assertNotIn(reason, self.output.read_text())
                with self.assertLogs(level='WARNING') as diagnostics, mock.patch.object(sys, 'stdout', io.StringIO()):
                    command.show_status(self.host)
                self.assertIn(host.BLOCK_REASONS[reason], ''.join(diagnostics.output))
                connect.assert_called_once()
                self.assertEqual([struct.unpack('>i', packet[:4])[0] for packet in channel.sent], [12])

    def assert_collection_warning(self, logs, role, stage, confirmed, action, reason):
        label = '安全操作员' if role == 2 else '系统管理员'
        warnings = [record.getMessage() for record in logs.records
                    if record.levelname == 'WARNING' and f'角色={label}' in record.getMessage()
                    and f'阶段={stage}' in record.getMessage()]
        self.assertEqual(len(warnings), 1, logs.output)
        self.assertIn('登录已确认=' + ('是' if confirmed else '否'), warnings[0])
        self.assertIn('处理=' + action, warnings[0])
        self.assertIn('原因=' + reason, warnings[0])
        self.assertRegex(warnings[0], r'耗时毫秒=\d+')
        output = ''.join(logs.output)
        self.assertNotRegex(output, r'[a-fA-F0-9]{64}')
        for secret in ('内部敏感测试文字', 'private-material', '20241223123456', 'fixture1', 'fixture2',
                       'operator-fixture', 'admin-fixture', 'primary.pem'):
            self.assertNotIn(secret, output)
        self.assertNotIn(stage, self.output.read_text())

    def test_interrupted_login_download_waits_for_next_full_collection(self):
        self.authorize({'version': 1, **CREDENTIALS, 'tls': {}})
        with mock.patch.object(protocol, 'tls_context'), \
                mock.patch.object(protocol, 'connection', side_effect=empty_sessions()):
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
        for role in (2, 1):
            # 应答最后一字节已到达。第二个角色断流时，第一份业务表也不能单独发布。
            partial = auth_reply() + transfer('account.txt', b'private-material')[:-1]
            for stage, detail, failed in (
                    ('账号资料下载', '应答提前结束', Channel(auth_reply())),
                    ('账号资料下载', '连接被重置', Channel(partial, ConnectionResetError('内部敏感测试文字'))),
                    ('账号资料下载', 'TLS连接中断', Channel(partial, ssl.SSLEOFError('内部敏感测试文字'))),
                    ('账号资料回执', '连接已断开', broken_ack(auth(role))),
                    ('版本资料下载', '通信超时', Channel(auth(role)[:-1], TimeoutError('内部敏感测试文字'))),
                    ('版本资料下载', '连接已断开', Channel(auth(role)[:-1], BrokenPipeError('内部敏感测试文字')))):
                attempt = ([empty_sessions()[0]] if role == 1 else []) + [failed]
                retry = empty_sessions()
                previous = self.good.read_bytes()
                with self.subTest(role=role, stage=stage, fault=type(failed.disconnect).__name__), \
                        mock.patch.object(protocol, 'tls_context'), \
                        mock.patch.object(protocol, 'connection', side_effect=attempt + retry) as connect:
                    with self.assertLogs(level='DEBUG') as logs:
                        result = service.collect_once(self.host)
                    self.assertEqual(result['device_state'], 'unavailable')
                    self.assertEqual(result['addresses'], ADDRESSES)
                    self.assertEqual((result['tables'], result['certificates']), ({}, []))
                    self.assertEqual(json.loads(self.output.read_text()), result)
                    self.assertEqual(self.good.read_bytes(), previous)
                    self.assertFalse(self.host.blocked.exists())
                    self.assertEqual(connect.call_count, len(attempt))
                    self.assert_collection_warning(logs, role, stage, True, '等待下轮采集', detail)
                    self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
                    self.assertEqual(connect.call_count, len(attempt) + 2)
                    for session in attempt + retry:
                        self.assertEqual(sum(packet[:4] == b'\0\0\0\x0c' for packet in session.sent), 1)

    def test_unconfirmed_reply_or_invalid_login_material_keeps_authentication_guard(self):
        for role in (2, 1):
            interrupted = Channel(b'')
            interrupted.sendall = mock.Mock(side_effect=BrokenPipeError('内部敏感测试文字'))
            for stage, confirmed, detail, failed in (
                    ('登录请求发送', False, '连接已断开', interrupted),
                    ('登录应答读取', False, '应答提前结束', Channel(auth_reply()[:-1])),
                    ('登录应答校验', False, '登录应答命令不符', Channel(frame(4, 17))),
                    ('登录应答校验', False, '未知登录结果', Channel(frame(12, 77))),
                    ('登录应答校验', False, 'UKey不可用', Channel(frame(12, -2))),
                    ('登录应答校验', False, 'PIN被拒绝', Channel(frame(12, -1))),
                    ('登录应答校验', False, 'UKey尝试次数超限', Channel(frame(12, -4))),
                    ('登录应答校验', False, '登录标志无效', Channel(frame(12, 17, bytes((0, 3, 14))))),
                    ('登录应答校验', False, '登录时间长度无效', Channel(frame(12, 17, bytes((0, 0, 9))))),
                    ('登录应答校验', False, '登录时间无效', Channel(auth_reply()[:-14] + b'20241323123456')),
                    ('账号资料校验', True, '格式或内容校验失败', broken_ack(auth(role, role_override=3 - role))),
                    ('版本资料校验', True, '格式或内容校验失败', Channel(auth(role, version=b'private-material'))),
                    ('账号资料下载', True, '格式或内容校验失败', Channel(auth_reply() + frame(4, 2))),
                    ('账号资料下载', True, '系统读写异常', Channel(auth_reply(), OSError(errno.EIO, '内部敏感测试文字'))),
                    ('账号资料下载', True, 'TLS通信异常', Channel(auth_reply(), ssl.SSLError('内部敏感测试文字'))),
                    ('账号资料下载', True, '证书校验失败', Channel(auth_reply(), ssl.SSLCertVerificationError('内部敏感测试文字')))):
                self.authorize({'version': 1, **CREDENTIALS, 'tls': {}})
                attempt = ([empty_sessions()[0]] if role == 1 else []) + [failed]
                with self.subTest(role=role, stage=stage, fault=detail), \
                        mock.patch.object(protocol, 'tls_context'), \
                        mock.patch.object(protocol, 'connection', side_effect=attempt) as connect:
                    with self.assertLogs(level='DEBUG') as logs:
                        result = service.collect_once(self.host)
                    self.assertEqual(result['device_state'], 'unauthorized')
                    self.assertTrue(self.host.blocked.exists())
                    if not confirmed:
                        self.assertEqual(self.host.block_reason(), 'authentication_uncertain')
                    self.assert_collection_warning(logs, role, stage, confirmed, '暂停自动认证', detail)
                    self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                    self.assertEqual(connect.call_count, len(attempt))
                    if failed is interrupted:
                        interrupted.sendall.assert_called_once()
                    self.assertNotIn(b'ip.txt', b''.join(failed.sent))
                    self.assertNotIn(b'certlist.txt', b''.join(failed.sent))

    def test_connection_and_business_download_diagnostics_do_not_publish_partial_data(self):
        self.authorize({'version': 1, **CREDENTIALS, 'tls': {}})
        for role, stage, failed in (
                (2, '管理连接', TimeoutError('内部敏感测试文字')),
                (2, '业务表读取', Channel(auth(2))),
                (1, '证书目录读取', Channel(auth(1))),
                (1, '证书读取', Channel(auth(1) + transfer('certlist.txt', CATALOG)))):
            sessions = ([empty_sessions()[0]] if role == 1 else []) + [failed]
            with self.subTest(stage=stage), mock.patch.object(protocol, 'tls_context'), \
                    mock.patch.object(protocol, 'connection', side_effect=sessions) as connect, \
                    self.assertLogs(level='DEBUG') as logs:
                current = service.collect_once(self.host)
                self.assertEqual(current['device_state'], 'unavailable')
                self.assertEqual((current['tables'], current['certificates']), ({}, []))
                self.assertFalse(self.host.blocked.exists())
                self.assertEqual(connect.call_count, len(sessions))
            connected = isinstance(failed, Channel)
            self.assert_collection_warning(logs, role, stage, connected, '等待下轮采集',
                                           '应答提前结束' if connected else '通信超时')

    def test_failed_tls_verification_is_not_retried_on_next_scheduled_collection(self):
        for failure, reason in ((protocol.Unauthorized(), 'authentication_failed'),
                                (protocol.HandshakeFailed(), 'tls_handshake_failed'),
                                (ssl.SSLCertVerificationError('内部敏感测试文字'), 'tls_certificate_failed')):
            self.authorize()
            with self.subTest(reason=reason), mock.patch.object(protocol, 'tls_context', return_value=object()), \
                    mock.patch.object(protocol, 'collect', side_effect=failure) as collect, \
                    self.assertLogs(level='WARNING') as logs:
                for _ in range(2):
                    self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                collect.assert_called_once()
                self.assertEqual(self.host.block_reason(), reason)
            self.assertIn(host.BLOCK_REASONS[reason], ''.join(logs.output))
            self.assertNotIn('内部敏感测试文字', ''.join(logs.output))
            self.assertNotIn(reason, self.output.read_text())

    def test_confirming_initialization_only_releases_the_local_managed_pause(self):
        with mock.patch.object(provision, 'convert', return_value=b'{"version":2}'):
            self.host.provision(b'{"version":2}')
        saved = self.host.authorization.read_bytes()
        self.host.gate(True, 'license_required')
        with mock.patch.object(protocol, 'tls_context'), mock.patch.object(protocol, 'collect') as collect:
            with self.maintenance_file('intent').open('rb') as intent:
                fcntl.flock(intent, fcntl.LOCK_SH | fcntl.LOCK_NB)
                with self.assertRaises(host.Busy):
                    self.host.resume_managed()
                self.assertEqual(self.host.block_reason(), 'license_required')
            self.assertTrue(self.host.resume_managed())
            self.assertFalse(self.host.resume_managed())
            collect.assert_not_called()
            self.assertFalse(self.host.blocked.exists())
            self.assertEqual(self.host.authorization.read_bytes(), saved)
            collect.side_effect = protocol.PasswordExpired()
            for _ in range(2):
                self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            collect.assert_called_once()
            self.assertEqual(self.host.block_reason(), 'password_expired')

    def test_managed_resume_cannot_override_manual_pause_revoke_binding_or_invalid_material(self):
        self.authorize()
        self.host.gate(True)
        with self.assertRaises(PermissionError):
            self.host.resume_managed()
        self.assertTrue(self.host.blocked.exists())
        self.host.authorization.unlink()
        self.host.gate(False)
        with mock.patch.object(provision, 'convert', return_value=b'{"version":2}'):
            self.host.provision(b'{"version":2}')
        self.host.gate(True)
        for marker in (self.host.auth_dir / 'paused', self.host.revoked):
            marker.touch()
            with self.assertRaises(PermissionError):
                self.host.resume_managed()
            marker.unlink()
        with self.assertRaises(ValueError):
            self.host.resume_managed()
        (self.root / 'etc/machine-id').write_text('b' * 32 + '\n')
        with self.assertRaises(protocol.Unauthorized):
            self.host.resume_managed()
        self.assertTrue(self.host.blocked.exists())

    def test_credential_file_copied_to_a_different_machine_does_not_login(self):
        self.authorize()
        identity = self.root / 'etc/machine-id'
        identity.write_text('b' * 32 + '\n')
        with mock.patch.object(protocol, 'collect') as connect:
            result = service.collect_once(self.host)
            self.assertEqual(result['device_state'], 'unauthorized')
            self.assertEqual(result['addresses'], ADDRESSES)
            self.assertNotIn('b' * 32, self.output.read_text())
            connect.assert_not_called()
        identity.unlink()
        self.host.revoke()
        self.assertEqual(service.collect_once(self.host)['device_state'], 'unconfigured')

    def test_interactive_source_never_places_keys_in_the_shared_directory(self):
        for name in ('ca.pem', 'client.pem', 'client.key'):
            path = self.host.auth_dir / name
            path.write_bytes(name.encode())
            path.chmod(0o600)
        values = ['fixture.invalid', '', 'fixture2', 'fixture-two', 'fixture1', 'fixture-one']
        with mock.patch.object(protocol, 'tls_context'), mock.patch.object(host, 'getpass', side_effect=values):
            self.host.authorize(self.host.interactive_authorization())
            data = self.host.credentials()
            self.assertEqual(data['tls']['client_private_key_pem'], 'client.key')
            self.assertNotIn('key_password', data['tls'])
            self.assertEqual(data['operator']['username'], 'fixture2')
            self.assertEqual(data['administrator']['username'], 'fixture1')
        self.assertEqual(list(self.conf.iterdir()), [])
        (self.host.auth_dir / 'client.key').chmod(0o644)
        with self.assertRaises(PermissionError):
            self.host.interactive_authorization()

    def test_private_authorization_and_reentry_protection(self):
        self.authorize()
        with self.host.lock(), self.assertRaises(BlockingIOError):
            service.collect_once(self.host)
        with self.assertRaises(ValueError):
            self.host.authorize(b'{"version":1,"version":1}')
        path = self.root / 'etc/mskdsp/vertical-backup/authorization.json'
        path.chmod(0o644)
        with mock.patch.object(protocol, 'collect') as collect:
            self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
            collect.assert_not_called()

    def test_busy_and_paused_still_publish_addresses(self):
        self.authorize()
        pause = self.root / 'etc/mskdsp/vertical-backup/paused'
        pause.touch()
        with mock.patch.object(protocol, 'collect') as collect, mock.patch.object(protocol, 'tls_context'):
            for marker in (True, False):
                if not marker:
                    pause.unlink()
                    self.maintenance.return_value = True
                result = service.collect_once(self.host)
                self.assertEqual(result['device_state'], 'busy')
                self.assertEqual(result['addresses'], ADDRESSES)
            collect.assert_not_called()

    def maintenance_file(self, kind):
        path = self.conf / ('.vertical-maintenance.' + kind)
        if not path.exists():
            path.touch(mode=0o600)
        return path

    def test_foreground_can_take_the_device_while_collection_tls_is_prepared(self):
        self.authorize()
        with self.maintenance_file('lock').open('rb') as foreground:
            def prepare(config, *, for_collection):
                self.assertTrue(for_collection)
                fcntl.flock(foreground, fcntl.LOCK_SH | fcntl.LOCK_NB)
                return object()

            with mock.patch.object(protocol, 'tls_context', side_effect=prepare) as setup, \
                    mock.patch.object(protocol, 'collect') as collect:
                result = service.collect_once(self.host)
                setup.assert_called_once()
                self.assertEqual(result['device_state'], 'busy')
                self.assertEqual(result['addresses'], ADDRESSES)
                collect.assert_not_called()
                self.assertFalse(self.host.blocked.exists())

    def test_all_foreground_holders_must_leave_before_the_next_collection(self):
        self.authorize()
        for kind in ('intent', 'lock'):
            path = self.maintenance_file(kind)
            before = path.stat()
            with self.subTest(kind=kind), mock.patch.object(protocol, 'tls_context'), \
                    mock.patch.object(protocol, 'collect', return_value=(TABLES, {})) as collect:
                with path.open('rb') as first, path.open('rb') as second:
                    fcntl.flock(first, fcntl.LOCK_SH | fcntl.LOCK_NB)
                    fcntl.flock(second, fcntl.LOCK_SH | fcntl.LOCK_NB)
                    for current in (first, second):
                        result = service.collect_once(self.host)
                        self.assertEqual(result['device_state'], 'busy')
                        self.assertEqual(result['addresses'], ADDRESSES)
                        self.assertEqual((result['tables'], result['certificates']), ({}, []))
                        self.assertFalse(self.host.blocked.exists())
                        collect.assert_not_called()
                        fcntl.flock(current, fcntl.LOCK_UN)
                self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
                collect.assert_called_once()
            self.assertTrue(os.path.samestat(before, path.stat()))
            self.assertEqual(path.read_bytes(), b'')

    def test_direct_deadline_protects_forwarding_even_after_the_container_releases_its_locks(self):
        self.authorize()
        boot_id = '7d32d62d-8a39-4760-9ed7-b682f42c0f38'
        boot = self.root / 'proc/sys/kernel/random/boot_id'
        boot.parent.mkdir(parents=True, exist_ok=True)
        boot.write_text(boot_id + '\n')
        marker = self.maintenance_file('direct')
        marker.write_text(f'{boot_id} {100_000_000_000:020d}')
        with mock.patch.object(protocol, 'tls_context'), \
                mock.patch.object(protocol, 'collect', return_value=(TABLES, {})) as collect, \
                mock.patch.object(host, 'boottime_ns', return_value=99_999_999_999) as clock:
            result = service.collect_once(self.host)
            self.assertEqual(result['device_state'], 'busy')
            self.assertEqual(result['addresses'], ADDRESSES)
            self.assertFalse(self.host.blocked.exists())
            collect.assert_not_called()
            clock.return_value = 100_000_000_000
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
            clock.return_value = 99_999_999_999
            boot.write_text('590230ba-f4d9-4b20-81bc-26cc8ac78b6a\n')
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
            marker.write_text('broken')
            self.assertEqual(service.collect_once(self.host)['device_state'], 'busy')
            self.assertEqual(collect.call_count, 2)
            self.assertEqual(marker.read_text(), 'broken')

    def test_unsafe_maintenance_files_yield_without_repair_writes_or_device_access(self):
        self.authorize()
        other = self.root / 'other-lock'
        other.touch(mode=0o600)
        with mock.patch.object(protocol, 'collect') as collect, mock.patch.object(protocol, 'tls_context'):
            for kind in ('intent', 'lock'):
                for fault in ('symlink', 'hardlink', 'fifo', 'mode', 'nonempty'):
                    path = self.conf / ('.vertical-maintenance.' + kind)
                    path.unlink(missing_ok=True)
                    with self.subTest(kind=kind, fault=fault):
                        if fault == 'symlink':
                            path.symlink_to(other)
                        elif fault == 'hardlink':
                            os.link(other, path)
                        elif fault == 'fifo':
                            os.mkfifo(path, 0o600)
                        elif fault == 'mode':
                            path.touch()
                            path.chmod(0o640)
                        else:
                            path.write_bytes(b'keep')
                            path.chmod(0o600)
                        before = path.lstat()
                        result = service.collect_once(self.host)
                        self.assertEqual(result['device_state'], 'busy')
                        self.assertEqual(result['addresses'], ADDRESSES)
                        self.assertFalse(self.host.blocked.exists())
                        self.assertTrue(os.path.samestat(before, path.lstat()))
                        if fault == 'nonempty':
                            self.assertEqual(path.read_bytes(), b'keep')
                        path.unlink()
            collect.assert_not_called()

    def test_exclusive_lock_covers_both_connections_and_releases_after_close(self):
        self.authorize({'version': 1, **CREDENTIALS, 'tls': {}})
        sessions = iter(empty_sessions())
        lock = self.conf / '.vertical-maintenance.lock'
        intent = self.conf / '.vertical-maintenance.intent'
        observed = []

        def confirm_ownership():
            with lock.open('rb') as handle, self.assertRaises(BlockingIOError):
                fcntl.flock(handle, fcntl.LOCK_SH | fcntl.LOCK_NB)
            with intent.open('rb') as handle:
                fcntl.flock(handle, fcntl.LOCK_SH | fcntl.LOCK_NB)
            observed.append(lock.stat().st_ino)

        @contextmanager
        def connection(*args):
            confirm_ownership()
            yield next(sessions)
            confirm_ownership()

        with mock.patch.object(protocol, 'tls_context'), mock.patch.object(protocol, 'connection', connection):
            self.assertEqual(service.collect_once(self.host)['device_state'], 'ready')
        self.assertEqual(observed, [lock.stat().st_ino] * 4)
        for path in (lock, intent):
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            self.assertEqual(path.stat().st_nlink, 1)
            self.assertEqual(path.stat().st_size, 0)
            with path.open('rb') as handle:
                fcntl.flock(handle, fcntl.LOCK_SH | fcntl.LOCK_NB)

    def test_intent_during_login_never_turns_an_unknown_or_rejected_result_into_busy(self):
        for response, expected in ((auth(2), None), (frame(12, 0, b'\x00'), 'credentials_rejected'),
                                   (frame(12, 17, b'\x00'), 'authentication_uncertain')):
            self.authorize({'version': 1, **CREDENTIALS, 'tls': {}})
            channel = Channel(response)
            with self.subTest(reason=expected), self.maintenance_file('intent').open('rb') as intent, \
                    mock.patch.object(protocol, 'tls_context'), \
                    mock.patch.object(protocol, 'connection', return_value=channel) as connect:
                def login_sent(packet):
                    channel.sent.append(packet)
                    fcntl.flock(intent, fcntl.LOCK_SH | fcntl.LOCK_NB)
                channel.sendall = login_sent
                result = service.collect_once(self.host)
                self.assertEqual(result['device_state'], 'unauthorized' if expected else 'busy')
                self.assertEqual(result['addresses'], ADDRESSES)
                self.assertEqual((result['tables'], result['certificates']), ({}, []))
                self.assertEqual(len(channel.sent), 1)
                if expected:
                    self.assertEqual(self.host.block_reason(), expected)
                    self.assertEqual(service.collect_once(self.host)['device_state'], 'unauthorized')
                else:
                    self.assertFalse(self.host.blocked.exists())
                connect.assert_called_once()
                with self.maintenance_file('lock').open('rb') as handle:
                    fcntl.flock(handle, fcntl.LOCK_SH | fcntl.LOCK_NB)

    def test_update_lock_blocks_only_the_equipment_login(self):
        self.authorize()
        lock = self.root / 'var/lib/mskdsp-update/execution.lock'
        lock.parent.mkdir()
        with lock.open('wb') as stream, mock.patch.object(protocol, 'collect') as collect, \
             mock.patch.object(protocol, 'tls_context'):
            fcntl.flock(stream, fcntl.LOCK_EX)
            result = service.collect_once(self.host)
            self.assertEqual(result['device_state'], 'busy')
            self.assertEqual(result['addresses'], ADDRESSES)
            collect.assert_not_called()
        lock.unlink()
        lock.symlink_to(self.unit)
        with mock.patch.object(protocol, 'collect') as collect:
            result = service.collect_once(self.host)
            self.assertEqual(result['device_state'], 'busy')
            self.assertEqual(result['addresses'], ADDRESSES)
            self.assertFalse(self.host.blocked.exists())
            collect.assert_not_called()

    def test_aggregate_bound_and_digest_changes(self):
        self.authorize()
        with mock.patch.object(protocol, 'tls_context'), mock.patch.object(service, 'MAX_BYTES', 320), \
             mock.patch.object(protocol, 'collect', return_value=(TABLES, {'a.pem': b'x' * 256})):
            self.assertEqual(service.collect_once(self.host)['device_state'], 'error')
        self.assertFalse(self.good.exists())
        with mock.patch.object(protocol, 'tls_context'), \
             mock.patch.object(protocol, 'collect', return_value=(TABLES, {})), \
             mock.patch.object(self.host, 'addresses', side_effect=[('ready', ADDRESSES), ('missing', [])]):
            result = service.collect_once(self.host)
            self.assertEqual(result['device_state'], 'error')
            self.assertEqual(result['addresses'], [])
            self.assertEqual(result['tables'], {})

    def test_only_live_management_connections_block(self):
        self.assertTrue(host.has_session('  1: 0100007F:2222 2C21160B:22B8 01 0'))
        self.assertTrue(host.has_session('  1: 00000000:2222 0000000000000000FFFF00002C21160B:22B8 02 0'))
        for line in ('  1: 0100007F:2222 2C21160B:22B8 06 0', '  1: 0100007F:2222 2C21160B:1234 01 0'):
            self.assertFalse(host.has_session(line))

    def test_installation_replaces_only_collector_and_keeps_credentials(self):
        self.authorize()
        authorization = self.root / 'etc/mskdsp/vertical-backup/authorization.json'
        saved = authorization.read_bytes()
        calls = []
        for payload in (b'v1', b'v2'):
            install.deploy(self.host, payload, lambda *args: calls.append(args))
        self.assertEqual(authorization.read_bytes(), saved)
        self.assertEqual((self.script.parent / 'mskdsp-vertical-backup.pyz').read_bytes(), b'v2')
        self.assertEqual(self.script.read_bytes(), SCRIPT)
        self.assertIn(('enable', '--now', 'mskdsp-vertical-backup.timer'), calls)
        settings = (self.unit.parent / 'mskdsp-vertical-backup.service').read_text()
        self.assertIn('ProtectSystem=strict', settings)
        self.assertNotIn('authorization.json', settings)
        def fail(*args):
            if args[0] == 'enable':
                raise RuntimeError('模拟启用失败')
        with self.assertRaises(RuntimeError):
            install.deploy(self.host, b'broken', fail)
        self.assertEqual((self.script.parent / 'mskdsp-vertical-backup.pyz').read_bytes(), b'v2')

    def prepare_preflight(self):
        for path in ('run/systemd/system', 'usr/bin'):
            (self.root / path).mkdir(parents=True)
        for name in ('systemctl', 'python3'):
            command = self.root / 'usr/bin' / name
            command.touch()
            command.chmod(0o755)

    def directory_metadata(self, entries):
        # 只模拟指定目录的属主、组和权限，不依赖 CI 账号的实际 GID，也不执行 chown。
        original = Path.lstat

        def lookup(path):
            if path not in entries:
                return original(path)
            mode, uid, gid = entries[path]
            return mock.Mock(st_mode=stat.S_IFDIR | mode, st_uid=uid, st_gid=gid)

        return mock.patch.object(Path, 'lstat', new=lookup)

    def test_preflight_checks_host_only_and_never_reads_credentials(self):
        self.prepare_preflight()
        with mock.patch.object(self.host, 'credentials', side_effect=AssertionError('预检禁止加载授权')):
            install.preflight(self.host)
            self.assertFalse((self.script.parent / 'mskdsp-vertical-backup.pyz').exists())
            self.assertFalse((self.host.state / 'collector.lock').exists())
            self.conf.chmod(0o777)
            with self.assertRaises(PermissionError):
                install.preflight(self.host)

    # 覆盖现场三级 0775、原有末级 0755 和仅末级组写，安装及升级均不得改动目录权限。
    def test_trusted_systemd_directories_allow_preflight_deploy_and_address_read(self):
        self.prepare_preflight()
        paths = (self.root / 'etc', self.root / 'etc/systemd', self.unit.parent)
        for payload, modes in ((b'v1', (0o775, 0o775, 0o775)),
                               (b'v2', (0o775, 0o775, 0o755)),
                               (b'v3', (0o755, 0o755, 0o775))):
            entries = {}
            for path, mode in zip(paths, modes):
                path.chmod(mode)
                entries[path] = (mode, self.host.owner, 0)
            run = mock.Mock()
            with self.subTest(modes=modes), self.directory_metadata(entries), \
                    mock.patch.object(host, 'verify_root_group') as verify:
                install.preflight(self.host)
                verify.assert_called()
                verify.reset_mock()
                install.deploy(self.host, payload, run)
                verify.assert_called()
                self.assertEqual((self.script.parent / 'mskdsp-vertical-backup.pyz').read_bytes(), payload)
                run.assert_any_call('enable', '--now', 'mskdsp-vertical-backup.timer')
                verify.reset_mock()
                self.assertEqual(self.host.addresses(), ('ready', ADDRESSES))
                verify.assert_called_once()
                self.assertEqual(tuple(stat.S_IMODE(path.stat().st_mode) for path in paths), modes)

    # 目录的组写兼容不能让同组可改写的服务文件成为采集依据。
    def test_trusted_systemd_directory_still_rejects_group_writable_unit(self):
        self.unit.chmod(0o664)
        with self.directory_metadata({self.unit.parent: (0o775, self.host.owner, 0)}), \
                mock.patch.object(host, 'verify_root_group') as verify:
            self.assertEqual(self.host.addresses(), ('error', []))
            verify.assert_called_once()

    def test_systemd_exception_rejects_unsafe_parents_and_does_not_extend_to_other_directories(self):
        self.prepare_preflight()
        parent = self.root / 'etc/systemd'
        owner = self.host.owner
        for path, metadata in ((parent, (0o775, owner, 100)), (parent, (0o777, owner, 0)),
                               (parent, (0o775, owner + 1, 0)), (self.unit.parent, (0o775, owner, 100)),
                               (self.unit.parent, (0o775, owner + 1, 0)), (self.unit.parent, (0o777, owner, 0)),
                               (self.unit.parent, (0o770, owner, 0)), (self.unit.parent, (0o2775, owner, 0)),
                               (self.host.auth_dir, (0o770, owner, 0)), (self.host.state, (0o770, owner, 0))):
            with self.subTest(path=path, metadata=metadata), self.directory_metadata({path: metadata}), \
                    mock.patch.object(host, 'verify_root_group') as verify, self.assertLogs(level='ERROR') as logs:
                with self.assertRaises(PermissionError):
                    install.preflight(self.host)
                verify.assert_not_called()
                self.assertIn(str(path), logs.output[0])
                self.assertIn(f'{metadata[0]:04o}', logs.output[0])

    def test_systemd_directories_require_verified_root_group_and_no_acl(self):
        self.prepare_preflight()

        def attributes(path, *, follow_symlinks):
            self.assertFalse(follow_symlinks)
            return ['system.posix_acl_default'] if path == directory else []

        for directory in (self.root / 'etc/systemd', self.unit.parent):
            with self.subTest(directory=directory), self.directory_metadata({directory: (0o775, self.host.owner, 0)}), \
                    mock.patch.object(host, 'verify_root_group', side_effect=ValueError('模拟账号记录')) as verify:
                with self.assertLogs(level='ERROR') as logs, self.assertRaises(PermissionError):
                    install.preflight(self.host)
                verify.assert_called_once()
                self.assertIn(str(directory), logs.output[0])
                self.assertNotIn('模拟账号记录', ''.join(logs.output))
                verify.reset_mock()
                with mock.patch.object(os, 'listxattr', side_effect=attributes), \
                        self.assertLogs(level='ERROR') as logs, self.assertRaises(PermissionError):
                    install.preflight(self.host)
                verify.assert_not_called()
                self.assertIn(str(directory), logs.output[0])
                self.assertIn('ACL', logs.output[0])


if __name__ == '__main__':
    unittest.main()
