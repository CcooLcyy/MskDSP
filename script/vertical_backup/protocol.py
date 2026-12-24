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
import time


ENDPOINT = ('11.22.33.44', 8888)
TABLE_FILES = {'network': 'ip.txt', 'routes': 'route.txt', 'tunnels': 'tunnel.txt', 'policies': 'rule.txt'}
LOGIN_FILES = ('account.txt', 'version.txt')
MAX_FILE = 4 * 1024 * 1024
USER = re.compile(r'[a-zA-Z0-9!@#$_+.=*?-]{1,32}')
CERT_NAME = re.compile(r'[A-Za-z0-9._ -]*\.(?:pem|cer|crt)', re.IGNORECASE | re.ASCII)
LOG = logging.getLogger(__name__)


class Unauthorized(Exception):
    """不允许尝试其他身份、自动改密或重发认证包。"""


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


def tls_context(config):
    require(isinstance(config, dict) and set(config) == {'version', 'operator', 'administrator', 'tls'})
    require(type(config['version']) is int and config['version'] == 1)
    for role in ('operator', 'administrator'):
        account = config[role]
        require(isinstance(account, dict) and set(account) == {'username', 'password'})
        require(isinstance(account['username'], str) and USER.fullmatch(account['username']))
        require(isinstance(account['password'], str) and re.fullmatch(r'[ -~]{1,32}', account['password']))
    require(config['operator']['username'] != config['administrator']['username'])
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
def connection(tls, context, deadline):
    with socket.create_connection(ENDPOINT, timeout=remaining(deadline)) as transport:
        transport.settimeout(remaining(deadline))
        try:
            stream = context.wrap_socket(transport, server_hostname=tls['server_name'])
        except ssl.SSLError as failure:
            raise Unauthorized() from failure
        with stream as session:
            pin = tls.get('server_certificate_sha256')
            if pin and not hmac.compare_digest(hashlib.sha256(session.getpeercert(binary_form=True)).hexdigest(), pin.lower()):
                raise Unauthorized()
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
    def __init__(self, stream, deadline):
        self.stream = stream
        self.deadline = deadline
        self.allowed = set(LOGIN_FILES)

    def read(self, size):
        result = bytearray()
        while len(result) < size:
            self.stream.settimeout(remaining(self.deadline))
            chunk = self.stream.recv(size - len(result))
            if not chunk:
                raise ConnectionError('纵密应答已截断')
            result.extend(chunk)
        return bytes(result)

    def pair(self):
        command, value = struct.unpack('>ii', self.read(8))
        LOG.debug('收到纵密应答头，命令=%d，参数=%d', command, value)
        return command, value

    def send(self, command, length, data):
        require(command in (12, 4, 5, 6))
        LOG.debug('发送纵密只读协议帧，命令=%d，长度=%d', command, 8 + len(data))
        self.stream.settimeout(remaining(self.deadline))
        self.stream.sendall(struct.pack('>ii', command, length) + data)

    def login(self, account, role, gate):
        name = account['username'].encode('ascii')
        digest = hashlib.new('sm3', name + account['password'].encode('ascii')).hexdigest().upper().encode()
        data = name + struct.pack('>i', len(digest)) + digest + bytes([role])
        # 发包前落盘。认证拒绝、断电或应答不明确都保留标记，不能定时盲重试。
        gate(True)
        try:
            self.send(12, len(name), data)
            require(self.pair() == (12, 17))
            _, update, length = self.read(3)
            require(update == 0 and length == 14)
            value = self.read(length).decode('ascii')
            require(value.isdigit())
            datetime.datetime.strptime(value, '%Y%m%d%H%M%S')
            validate_accounts(self.download('account.txt'), account['username'], role)
            version, newline, _ = self.download('version.txt').decode('utf-8').partition('\n')
            version = version.rstrip('\r')
            require(newline and 0 < len(version) <= 128 and re.fullmatch(r'[ -~]+', version))
            require(version.replace('wireless', '').strip())
        except (OSError, ValueError) as failure:
            raise Unauthorized() from failure
        self.allowed = set(TABLE_FILES.values()) if role == 2 else {'certlist.txt'}
        gate(False)

    def download(self, path):
        require(path in self.allowed)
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
                self.send(6, 0, b'')
                return bytes(data)
            require(command == 5 and (1 if login else 0) <= count <= 1452 and len(data) + count <= limit)
            data.extend(self.read(count))


def collect(config, context, gate, check):
    deadline = time.monotonic() + 75
    check()
    with connection(config['tls'], context, deadline) as channel:
        operator = Reader(channel, deadline)
        operator.login(config['operator'], 2, gate)
        tables = {kind: operator.download(filename) for kind, filename in TABLE_FILES.items()}
        # 原协议没有原子导出命令，复读比对，避免一轮中跨越人工配置变更。
        for key, filename in TABLE_FILES.items():
            require(tables[key] == operator.download(filename))
    check()
    with connection(config['tls'], context, deadline) as channel:
        administrator = Reader(channel, deadline)
        administrator.login(config['administrator'], 1, gate)
        directory = administrator.download('certlist.txt')
        paths = catalog(directory)
        validate_tables(tables, paths.keys())
        administrator.allowed.update(paths.values())
        certificates = {}
        total = sum(len(raw) for raw in tables.values())
        for name, path in sorted(paths.items()):
            raw = administrator.download(path)
            total += len(raw)
            require(total <= 24 * 1024 * 1024)
            validate_certificate(raw)
            certificates[name] = raw
        require(directory == administrator.download('certlist.txt'))
    LOG.info('纵密配置只读采集完成，业务表=%d，加密网关证书=%d', len(tables), len(certificates))
    return tables, certificates
