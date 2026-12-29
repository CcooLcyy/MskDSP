"""固定目标、双向 TLS、装置身份核对和只读文件传输。"""

from __future__ import annotations

import base64
import contextlib
import datetime
import hashlib
import hmac
import ipaddress
import logging
import os
import re
import socket
import ssl
import struct
import subprocess
import time


ENDPOINT = ('11.22.33.44', 8888)
MAINTENANCE_SOURCE = ('11.22.33.2', 0)
TABLE_FILES = {'network': 'ip.txt', 'routes': 'route.txt', 'tunnels': 'tunnel.txt', 'policies': 'rule.txt'}
LOGIN_FILES = ('account.txt', 'version.txt')
MAX_FILE = 4 * 1024 * 1024
USER = re.compile(r'[a-zA-Z0-9!@#$_+.=*?-]{1,32}')
CERT_NAME = re.compile(r'[A-Za-z0-9._ -]*\.(?:pem|cer|crt)', re.IGNORECASE | re.ASCII)
LOG = logging.getLogger(__name__)


class Unauthorized(Exception):
    """不允许尝试其他身份、自动改密或重发认证包。"""

    reason = 'authentication_failed'


class CertificateFailed(Unauthorized):
    reason = 'tls_certificate_failed'


class HandshakeFailed(Unauthorized):
    reason = 'tls_handshake_failed'


class CredentialsRejected(Unauthorized):
    reason = 'credentials_rejected'


class AccountLocked(Unauthorized):
    reason = 'account_locked'


class AuthenticationUncertain(Unauthorized):
    reason = 'authentication_uncertain'

    def __init__(self, detail='认证结果不确定'):
        super().__init__(detail)
        self.detail = detail


class LicenseRequired(Unauthorized):
    reason = 'license_required'


class PasswordExpired(Unauthorized):
    reason = 'password_expired'


class Busy(Exception):
    """检测到前台操作，留待下一轮。"""


class _TransferInterrupted(ConnectionError):
    """仅由收发套接字的代码产生，不能把本机文件错误当成装置断流。"""

    def __init__(self, detail):
        super().__init__(detail)
        self.detail = detail


def _fault_detail(error):
    # 只返回预定义分类。第三方异常、解码失败的字节和登录时间均可能含敏感数据。
    if isinstance(error, (_TransferInterrupted, AuthenticationUncertain)):
        return error.detail
    if isinstance(error, Busy):
        return '维护避让'
    if isinstance(error, Unauthorized):
        return {
            'tls_certificate_failed': '证书校验失败',
            'tls_handshake_failed': 'TLS握手失败',
            'credentials_rejected': '凭据被拒绝',
            'account_locked': '账号锁定',
            'license_required': '需要激活',
            'password_expired': '密码过期',
        }.get(error.reason, '认证结果不确定')
    if isinstance(error, (TimeoutError, socket.timeout)):
        return '通信超时'
    if isinstance(error, (ConnectionError, ssl.SSLEOFError, ssl.SSLZeroReturnError)):
        return '连接中断'
    if isinstance(error, ssl.SSLCertVerificationError):
        return '证书校验失败'
    if isinstance(error, ssl.SSLError):
        return 'TLS通信异常'
    if isinstance(error, UnicodeError):
        return '编码无效'
    if isinstance(error, ValueError):
        return '格式或内容校验失败'
    return '系统读写异常'


def _report_failure(role, stage, accepted, error, recoverable, started):
    LOG.warning('纵密采集异常，角色=%s，阶段=%s，登录已确认=%s，原因=%s，处理=%s，耗时毫秒=%d',
                '安全操作员' if role == 2 else '系统管理员', stage, '是' if accepted else '否',
                _fault_detail(error), '等待下轮采集' if recoverable else '暂停自动认证',
                (time.monotonic() - started) * 1000)


@contextlib.contextmanager
def _observe(role, stage, *, accepted=True):
    """记录登录流程以外的失败。原始错误仍由采集服务按既有规则发布状态。"""
    started = time.monotonic()
    try:
        yield
    except (Unauthorized, OSError, ValueError) as failure:
        protected = isinstance(failure, (Unauthorized, ssl.SSLCertVerificationError))
        _report_failure(role, stage, accepted, failure, not protected, started)
        raise


def require(expression: bool) -> None:
    if not expression:
        raise ValueError('纵密资料校验未通过')


@contextlib.contextmanager
def memory_file(contents):
    # 凭据不经过命令行、环境变量或磁盘临时文件。即使装载失败也释放匿名文件。
    descriptor = os.memfd_create('mskdsp-tls', os.MFD_CLOEXEC)
    with os.fdopen(descriptor, 'wb') as stream:
        stream.write(contents.encode('ascii'))
        stream.flush()
        stream.seek(0)
        yield f'/proc/self/fd/{descriptor}'


def validate_accounts_config(config):
    require(type(config['version']) is int and config['version'] in (1, 2))
    field = 'login_digest' if config['version'] == 2 else 'password'
    for role in ('operator', 'administrator'):
        account = config[role]
        require(isinstance(account, dict) and set(account) == {'username', field})
        require(isinstance(account['username'], str) and USER.fullmatch(account['username']))
        pattern = r'[0-9A-F]{64}' if field == 'login_digest' else r'[ -~]{1,32}'
        require(isinstance(account[field], str) and re.fullmatch(pattern, account[field]))
    require(config['operator']['username'] != config['administrator']['username'])


def _collection_ciphers(context):
    # 现场配套装置协商的 TLS 1.2 套件。只补这一项，原有优先级及独立的 TLS 1.3 列表不变。
    suite = 'AES256-GCM-SHA384'
    names = [item['name'] for item in context.get_ciphers() if item['protocol'] != 'TLSv1.3']
    if not names or suite in names:
        return
    try:
        # 只读本机默认策略，不传采集资料，不访问装置，不指定安全级别或覆盖系统策略。
        env = {key: value for key, value in os.environ.items() if key.startswith('OPENSSL_')}
        policy = subprocess.run(
            ['/usr/bin/openssl', 'ciphers', '-s', '-tls1_2'], stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=True, timeout=1, env=env,
        )
    except (OSError, subprocess.SubprocessError):
        LOG.warning('无法核对本机 TLS 套件，纵密采集沿用原有列表')
        return
    if suite.encode('ascii') in policy.stdout.strip().split(b':'):
        context.set_ciphers(':'.join([*names, suite]))


def tls_context(config, *, for_collection=False):
    require(isinstance(config, dict) and set(config) == {'version', 'operator', 'administrator', 'tls'})
    validate_accounts_config(config)
    tls = config['tls']
    mandatory = {'server_name', 'ca_pem', 'client_certificate_pem', 'client_private_key_pem'}
    require(isinstance(tls, dict) and mandatory <= set(tls) <= mandatory | {'key_password', 'server_certificate_sha256'})
    require(all(isinstance(value, str) and value and '\x00' not in value for value in tls.values()))
    require(re.fullmatch(r'[A-Za-z0-9.:-]{1,253}', tls['server_name']))
    if ':' in tls['server_name']:
        ipaddress.IPv6Address(tls['server_name'])
    if 'server_certificate_sha256' in tls:
        require(re.fullmatch(r'[A-Fa-f0-9]{64}', tls['server_certificate_sha256']))
    # 授权时先确认宿主机有协议所用的摘要算法，缺失时不发出任何登录请求。
    hashlib.new('sm3')
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    if config['version'] == 2:
        # 新版配套信任文件是由 CA 签发的指定服务端证书，不是自签根。
        # 仅对这一个锚点限定信任，握手仍检查名称和有效期，发登录前再核对叶证书。
        require(tls['server_name'] == 'NARI' and 'server_certificate_sha256' in tls)
        anchor = ssl.PEM_cert_to_DER_cert(tls['ca_pem'])
        require(hmac.compare_digest(hashlib.sha256(anchor).hexdigest(), tls['server_certificate_sha256']))
        # Python 3.9 尚未导出该枚举，宿主机 OpenSSL 1.1.1 已支持相同验证标志。
        context.verify_flags |= getattr(ssl, 'VERIFY_X509_PARTIAL_CHAIN', 0x80000)
        if for_collection:
            _collection_ciphers(context)
    context.load_verify_locations(cadata=tls['ca_pem'])
    with memory_file(tls['client_certificate_pem']) as cert, memory_file(tls['client_private_key_pem']) as key:
        context.load_cert_chain(cert, key, password=lambda: tls.get('key_password', ''))
    return context


def remaining(deadline):
    duration = deadline - time.monotonic()
    if duration <= 0:
        raise TimeoutError('纵密采集已超时')
    return min(6.0, duration)


@contextlib.contextmanager
def connection(tls, context, deadline, check=None):
    # 维护通路由现场独立部署，采集器既不修改网络也不借用调度专网或默认出口。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as transport:
        transport.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b'eth0.108\0')
        transport.bind(MAINTENANCE_SOURCE)
        transport.settimeout(remaining(deadline))
        transport.connect(ENDPOINT)
        # TCP 连接可能已经等待数秒，握手前再次让行，排除刚建立的本机连接。
        if check is not None:
            check(transport)
        transport.settimeout(remaining(deadline))
        try:
            stream = context.wrap_socket(transport, server_hostname=tls['server_name'])
        except ssl.SSLEOFError:
            # 只在建立 TLS 前识别对端断流。此时还没有发送装置登录报文。
            raise
        except ssl.SSLCertVerificationError as failure:
            raise CertificateFailed() from failure
        except ssl.SSLError as failure:
            raise HandshakeFailed() from failure
        with stream as session:
            pin = tls.get('server_certificate_sha256')
            if pin and not hmac.compare_digest(hashlib.sha256(session.getpeercert(binary_form=True)).hexdigest(), pin.lower()):
                raise CertificateFailed()
            cipher = session.cipher()
            if cipher:
                LOG.info('纵密采集连接已通过校验，协议=%s，套件=%s', session.version(), cipher[0])
            yield session


def decode_text(raw):
    try:
        return raw.decode('utf-8').lstrip('\ufeff')
    except UnicodeDecodeError:
        return raw.decode('gbk')


def validate_accounts(raw, name, expected_role):
    found = set()
    for row in decode_text(raw).split('\n'):
        if not row.strip():
            continue
        fields = row.rstrip('\r').rstrip(',').split(',')
        require(len(fields) == 8 and USER.fullmatch(fields[0]) and fields[1] in ('1', '2', '3'))
        require(fields[0] not in found and not re.search(r'[\x00-\x1f\x7f-\x9f]', row.rstrip('\r')))
        found.add(fields[0])
        if fields[0] == name:
            require(fields[1] == str(expected_role))
    require(name in found)


def catalog(data):
    paths, seen = {}, set()
    for row in data.decode('utf-8').split('\n'):
        if not row.strip():
            continue
        fields = row.rstrip('\r').split(',')
        require(len(fields) >= 3 and fields[0].startswith('/log/') and re.fullmatch(r'\+?0*[0-5]', fields[1]))
        path = fields[0][5:]
        name = path.removeprefix('cert_files/')
        require(len(path) <= 122 and '..' not in name and CERT_NAME.fullmatch(name))
        # 请求命令只发基本名，禁止两个目录或不同类别共用同名文件。
        require(name.lower() not in seen and len(seen) < 1024)
        seen.add(name.lower())
        if fields[1].endswith('5'):
            paths[name] = path
    return paths


def validate_certificate(raw):
    require(0 < len(raw) <= MAX_FILE)
    if raw[0] != 0x30:
        text = raw.decode('utf-8').strip()
        begin, end = '-----BEGIN CERTIFICATE-----', '-----END CERTIFICATE-----'
        require(text.startswith(begin) and text.endswith(end))
        body = text[len(begin):-len(end)].encode('ascii').translate(None, b' \t\n\r\f')
        der = base64.b64decode(body, validate=True)
        require(base64.b64encode(der) == body)
    else:
        der = raw
    # 限定一个完整的证书对象，拒绝私钥、证书申请和拼接在证书尾部的额外正文。
    require(len(der) >= 4 and der[0] == 0x30)
    count = der[1] & 0x7f if der[1] >= 128 else 0
    require(count <= 4 and (count > 0 or der[1] < 128))
    length = int.from_bytes(der[2:2 + count], 'big') if count else der[1]
    require(2 + count + length == len(der))
    try:
        # 只作 X.509 语法检查。装置导出的证书绝不加入维护连接的信任库。
        ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT).load_verify_locations(cadata=der)
    except ssl.SSLError as error:
        raise ValueError('类别 5 文件不是有效的证书') from error


def number(text, lower=0, upper=0xffffffff):
    require(text.isascii() and text.isdigit())
    value = int(text)
    require(lower <= value <= upper)
    return value


def ipv4(text):
    address = ipaddress.IPv4Address(text)
    require(str(address) == text)
    return int(address)


def prefix(mask):
    bits = ipv4(mask)
    require(not bits or (bits | (bits - 1)) == 0xffffffff)
    return bin(bits).count('1')


def cidr(text, mask):
    address, _, length = text.partition('/')
    ipv4(address)
    require(number(length, 0, 32) == prefix(mask))
    return address


def route_fields(fields):
    # 只按装置读协议校验。保留原始内容，允许旧路由名称和读取兼容的 VLAN 写法。
    destination = cidr(fields[1], fields[2])
    ipv4(fields[3])
    interface, separator, vlan = fields[4].rpartition('.')
    if not separator:
        interface, vlan = fields[4], '0'
    require(interface.strip() and '.' not in interface and '/' not in interface)
    number(vlan, 0, 4094)
    extra = ('', '', '')
    if len(fields) == 9:
        require(fields[5] == 'table')
        number(fields[6])
        extra = (fields[6], cidr(fields[7], fields[8]), fields[8])
    return (fields[0], interface, vlan, destination, fields[2], fields[3], *extra)


def checked_fields(kind, fields, names, ids):
    required = fields[:13] if kind == 'policies' else fields
    require(all(value.strip() for value in required))
    if kind == 'routes':
        return route_fields(fields)
    if kind == 'network':
        require(fields[0].isascii() and len(fields[0]) <= 10)
        number(fields[1])
        number(fields[2])
        ipv4(fields[3])
        prefix(fields[4])
        number(fields[5], 0, 4094)
        # 对齐上位机读取时解码后的容量检查，未知数字枚举仍可只读备份。
        interfaces = ('eth0', 'eth1', 'eth2', 'eth3', 'eth4', 'eth5', 'eth6', 'BRIDGE')
        types = ('PRIVATE', 'PUBLIC', 'BACKUP', 'CONFIG', 'BRIDGE')
        for index, choices in ((1, interfaces), (2, types)):
            if len(fields[index]) == 1 and int(fields[index]) < len(choices):
                fields[index] = choices[int(fields[index])]
        return fields
    identifier = number(fields[1 if kind == 'tunnels' else 0], 1, 102400)
    require(identifier not in ids)
    ids.add(identifier)
    number(fields[2])
    if kind == 'tunnels':
        for index in (3, 4, 6):
            ipv4(fields[index])
        number(fields[8], 1, 10000)
        number(fields[9], 10240, 2147493647)
        if fields[2] != '2':
            require(fields[5] in names and (fields[6] == '0.0.0.0' or fields[7] in names))
    else:
        number(fields[1], 1, 102400)
        number(fields[7])
        number(fields[8])
        for index in (3, 5):
            require(ipv4(fields[index]) <= ipv4(fields[index + 1]))
        for index in (9, 11):
            require(number(fields[index], 0, 65535) <= number(fields[index + 1], 0, 65535))
        if len(fields) == 13:
            fields.append('')
    return fields


def validate_tables(tables, names):
    require(tables.keys() == TABLE_FILES.keys())
    widths = {'network': (6,), 'routes': (5, 9), 'tunnels': (10,), 'policies': (13, 14)}
    for kind, data in tables.items():
        require(len(data) <= MAX_FILE and b'PRIVATE KEY' not in data and b'CERTIFICATE REQUEST' not in data)
        rows, size = 0, 0
        ids, seen = set(), set()
        lines = decode_text(data).split('\n')
        for index, line in enumerate(lines):
            if index < len(lines) - 1:
                line = line.removesuffix('\r')
            if not line.strip() or line.startswith('#'):
                continue
            rows += 1
            require(rows <= (10240 if kind == 'tunnels' else 102400))
            fields = line.removesuffix(',').split(',')
            require(len(fields) in widths[kind] and not re.search(r'[\x00-\x1f\x7f-\x9f]', line))
            normalized = checked_fields(kind, fields, names, ids)
            for value in normalized:
                length = len(value.encode('utf-8'))
                size += length + 1
                require(length <= 4096 and size <= MAX_FILE)
            if kind != 'tunnels':
                identity = {'network': normalized, 'routes': normalized[1:], 'policies': normalized[1:13]}[kind]
                key = tuple(identity)
                require(key not in seen)
                seen.add(key)


class Reader:
    def __init__(self, stream, deadline, check=None):
        self.stream = stream
        self.deadline = deadline
        self.allowed = set(LOGIN_FILES)
        self.check = check
        self.next_check = None

    def yield_to_maintenance(self):
        if self.check is not None:
            self.check(self.stream)
            self.next_check = time.monotonic() + 1

    def _transfer(self, operation, argument):
        try:
            self.stream.settimeout(remaining(self.deadline))
            return operation(argument)
        except (TimeoutError, socket.timeout):
            raise _TransferInterrupted('通信超时') from None
        except (ssl.SSLEOFError, ssl.SSLZeroReturnError):
            raise _TransferInterrupted('TLS连接中断') from None
        except ConnectionResetError:
            raise _TransferInterrupted('连接被重置') from None
        except BrokenPipeError:
            raise _TransferInterrupted('连接已断开') from None
        except ConnectionError:
            raise _TransferInterrupted('连接中断') from None

    def read(self, size):
        result = bytearray()
        while len(result) < size:
            if self.next_check is not None and time.monotonic() >= self.next_check:
                self.yield_to_maintenance()
            chunk = self._transfer(self.stream.recv, size - len(result))
            if not chunk:
                raise _TransferInterrupted('应答提前结束')
            result.extend(chunk)
        return bytes(result)

    def pair(self):
        command, value = struct.unpack('>ii', self.read(8))
        LOG.debug('收到纵密应答头，命令=%d，参数=%d', command, value)
        return command, value

    def send(self, command, length, data):
        require(command in (12, 4, 5, 6))
        LOG.debug('发送纵密只读协议帧，命令=%d，长度=%d', command, 8 + len(data))
        self._transfer(self.stream.sendall, struct.pack('>ii', command, length) + data)

    def _read_login_reply(self):
        command, reply = self.pair()
        if command != 12:
            raise AuthenticationUncertain('登录应答命令不符')
        if reply == 0:
            # 与上位机按相同边界识别拒绝和锁定。不记录原文，也不按装置秒数重试。
            length = self.read(1)[0]
            if length == 0:
                raise CredentialsRejected()
            if length > 127:
                raise AuthenticationUncertain('锁定应答长度无效')
            self.read(length)
            raise AccountLocked()
        if reply == 1:
            raise LicenseRequired()
        if reply != 17:
            # 和上位机使用相同的已知结果分类，仅用于诊断，不切换登录方式。
            detail = {-2: 'UKey不可用', -1: 'PIN被拒绝', -4: 'UKey尝试次数超限'}
            raise AuthenticationUncertain(detail.get(reply, '未知登录结果'))
        _, update, length = self.read(3)
        if update not in (0, 2):
            raise AuthenticationUncertain('登录标志无效')
        if length != 14:
            raise AuthenticationUncertain('登录时间长度无效')
        return update, self.read(length)

    def login(self, account, role, gate):
        name = account['username'].encode('ascii')
        if 'login_digest' in account:
            digest = account['login_digest'].encode('ascii')
        else:
            digest = hashlib.new('sm3', name + account['password'].encode('ascii')).hexdigest().upper().encode()
        data = name + struct.pack('>i', len(digest)) + digest + bytes([role])
        self.yield_to_maintenance()
        # 在登录结果确定前，断电或应答中断不能被当作一次可重试的让行。
        self.next_check = None
        started = time.monotonic()
        stage = '登录请求发送'
        # 轮次截止时尚未发包，不留下需要人工核查的登录标记。
        remaining(self.deadline)
        # 发包前落盘。认证拒绝、断电或应答不明确都保留标记，不能定时盲重试。
        accepted = False
        gate(True)
        try:
            self.send(12, len(name), data)
            stage = '登录应答读取'
            update, timestamp = self._read_login_reply()
            stage = '登录应答校验'
            try:
                require(timestamp.isdigit())
                datetime.datetime.strptime(timestamp.decode('ascii'), '%Y%m%d%H%M%S')
            except ValueError:
                raise AuthenticationUncertain('登录时间无效') from None
            if update == 2:
                raise PasswordExpired()
            accepted = True
            # 先核对已经收齐的身份资料，不能让回执断流掩盖角色错误。
            stage = '账号资料下载'
            accounts = self._download_body('account.txt')
            stage = '账号资料校验'
            validate_accounts(accounts, account['username'], role)
            stage = '账号资料回执'
            self.send(6, 0, b'')
            stage = '版本资料下载'
            raw_version = self._download_body('version.txt')
            stage = '版本资料校验'
            version, newline, _ = raw_version.decode('utf-8').partition('\n')
            version = version.rstrip('\r')
            require(newline and 0 < len(version) <= 128 and re.fullmatch(r'[ -~]+', version))
            require(version.replace('wireless', '').strip())
            stage = '版本资料回执'
            self.send(6, 0, b'')
        except (Busy, Unauthorized, OSError, ValueError) as failure:
            # 只在本轮完整确认该角色登录后放行明确的断流或维护避让。
            # 不重发、不换角色。由现有定时器在下一轮重新执行所有前置检查。
            recoverable = accepted and isinstance(failure, (Busy, _TransferInterrupted))
            if recoverable:
                gate(False)
            if isinstance(failure, AuthenticationUncertain):
                stage = '登录应答校验'
            _report_failure(role, stage, accepted, failure, recoverable, started)
            if recoverable or isinstance(failure, (Unauthorized, ssl.SSLCertVerificationError)):
                raise
            raise AuthenticationUncertain() from None
        self.allowed = set(TABLE_FILES.values()) if role == 2 else {'certlist.txt'}
        gate(False)

    def download(self, path):
        body = self._download_body(path)
        self.send(6, 0, b'')
        return body

    def _download_body(self, path):
        require(path in self.allowed)
        self.yield_to_maintenance()
        base = path.rsplit('/', 1)[-1].encode('ascii')
        self.send(4, len(base), base)
        command, status = self.pair()
        require(command == 4 and status in (0, 1))
        size = self.read(1)[0]
        require(0 < size <= 127)
        returned = self.read(size)
        require(returned in (path.encode('ascii'), ('/log/' + path).encode('ascii')))
        self.send(5, len(returned), returned)
        data = bytearray()
        login = path in LOGIN_FILES
        limit = 256 * 1024 if login else MAX_FILE
        while True:
            command, count = self.pair()
            if command == 6:
                require(0 <= count <= limit and (path != 'version.txt' or count > 0))
                require(data or path in TABLE_FILES.values() or path == 'certlist.txt')
                return bytes(data)
            require(command == 5 and (1 if login else 0) <= count <= 1452 and len(data) + count <= limit)
            data.extend(self.read(count))


@contextlib.contextmanager
def _session(config, context, deadline, gate, check, role):
    check()
    with contextlib.ExitStack() as stack:
        with _observe(role, '管理连接', accepted=False):
            channel = stack.enter_context(connection(config['tls'], context, deadline, check))
        reader = Reader(channel, deadline, check)
        reader.login(config['operator' if role == 2 else 'administrator'], role, gate)
        yield reader


def collect(config, context, gate, check):
    deadline = time.monotonic() + 75
    with _session(config, context, deadline, gate, check, 2) as operator:
        with _observe(2, '业务表读取'):
            tables = {kind: operator.download(filename) for kind, filename in TABLE_FILES.items()}
        # 原协议没有原子导出命令，复读比对，避免一轮中跨越人工配置变更。
        with _observe(2, '业务表复核'):
            for key, filename in TABLE_FILES.items():
                require(tables[key] == operator.download(filename))
    with _session(config, context, deadline, gate, check, 1) as administrator:
        with _observe(1, '证书目录读取'):
            directory = administrator.download('certlist.txt')
            paths = catalog(directory)
        with _observe(1, '业务表与证书关联校验'):
            validate_tables(tables, paths.keys())
        with _observe(1, '证书读取'):
            administrator.allowed.update(paths.values())
            certificates = {}
            total = sum(len(raw) for raw in tables.values())
            for name, path in sorted(paths.items()):
                raw = administrator.download(path)
                total += len(raw)
                require(total <= 24 * 1024 * 1024)
                validate_certificate(raw)
                certificates[name] = raw
        with _observe(1, '证书目录复核'):
            require(directory == administrator.download('certlist.txt'))
    LOG.info('纵密配置只读采集完成，业务表=%d，加密网关证书=%d', len(tables), len(certificates))
    return tables, certificates
