"""宿主机信任边界、私有文件发布和维护避让。"""

from __future__ import annotations

from contextlib import contextmanager
import fcntl
from getpass import getpass, GetPassWarning
import hashlib
import hmac
import ipaddress
import json
import logging
import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile
import warnings

from update.lower_update_task import TrustCheckError, require_no_acl, verify_root_group

from . import protocol


MAX_AUTH = 1024 * 1024
KEYS = ('TARGET_DEVICE', 'LOCAL_RTU_ADDRESS', 'LOCAL_SECURITY_ADDRESS', 'LOCAL_GATEWAY_ADDRESS',
        'REMOTE_RTU_ADDRESS', 'REMOTE_SECURITY_ADDRESS', 'REMOTE_GATEWAY_ADDRESS')


class Busy(Exception):
    """检测到前台操作，留待下一轮。"""


def unique_object(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError('授权字段重复')
    return result


def parse_authorization(raw):
    if len(raw) > MAX_AUTH:
        raise ValueError('授权资料超过上限')
    return json.loads(raw.decode('utf-8'), object_pairs_hook=unique_object)


def parse_addresses(raw):
    if b'\0' in raw:
        raise ValueError('纵密脚本包含无效字符')
    lines = raw.decode('utf-8').splitlines()
    if lines[:2] != ['#!/usr/bin/env bash', 'set -Eeuo pipefail']:
        raise ValueError('纵密脚本头无效')
    first = next((i for i in range(2, len(lines)) if lines[i].strip() and not lines[i].lstrip().startswith('#')), 2)
    values = []
    for index, line in enumerate(lines):
        match = re.match(r'^\s*readonly\s+(\w+)(?==|\s|$)', line)
        if not match or match[1] not in KEYS:
            continue
        key = match[1]
        literal = re.fullmatch(r"readonly " + key + r"='([^']+)'", line)
        if index != first + KEYS.index(key) or not literal:
            raise ValueError('纵密地址声明重复或格式无效')
        values.append(literal[1])
    if len(values) != 7 or values[0] != 'MskDSP':
        raise ValueError('纵密地址或目标设备不完整')
    addresses = [str(ipaddress.IPv4Address(value)) for value in values[1:]]
    if addresses != values[1:]:
        raise ValueError('纵密地址不是规范 IPv4')
    return addresses


def has_session(text):
    # Linux 的 /proc/net/tcp 以主机字节序展示 IPv4，兼容映射的 IPv6 连接。
    for line in text.splitlines():
        fields = line.split()
        if len(fields) >= 4 and fields[3] in ('01', '02', '03') and fields[2].upper() in (
                '2C21160B:22B8', '0000000000000000FFFF00002C21160B:22B8'):
            return True
    return False


def sync_directory(path):
    fd = os.open(path, os.O_DIRECTORY | os.O_RDONLY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def atomic_write(path, payload, mode=0o600):
    descriptor, temporary = tempfile.mkstemp(dir=path.parent, prefix='.' + path.name + '.tmp.')
    try:
        with os.fdopen(descriptor, 'wb') as stream:
            os.fchmod(stream.fileno(), mode)
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
        sync_directory(path.parent)
    finally:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass


def reject_directory(path, info, reason):
    # 仅记录固定目录和权限信息，不转发账号查询结果或底层异常。
    logging.error('纵密采集目录检查失败，路径 %s，权限 %04o，UID %d，GID %d，原因 %s',
                  path, stat.S_IMODE(info.st_mode), info.st_uid, info.st_gid, reason)
    raise PermissionError(reason) from None


class Host:
    def __init__(self, root=Path('/'), owner=0):
        self.root = root
        self.owner = owner
        self.auth_dir = root / 'etc/mskdsp/vertical-backup'
        self.state = root / 'var/lib/mskdsp-vertical-backup'
        self.conf = root / 'data/mskdsp/conf'
        self.authorization = self.auth_dir / 'authorization.json'
        self.blocked = self.state / 'authentication.blocked'
        # 仅对固定的系统祖先核验 root 组写权限，不能扩展到存放服务定义的 system 目录。
        self.system_dirs = {root / name for name in ('usr', 'usr/local', 'usr/local/libexec', 'etc', 'etc/systemd')}

    def directory(self, path, *, private=False, create=False):
        # 生产入口始终从 / 开始，不允许由环境变量、账号字符串或装置回包选择路径。
        current = self.root
        checked = False
        for name in path.relative_to(self.root).parts:
            if name in ('.', '..'):
                raise ValueError('宿主机目录不合法')
            current /= name
            restricted = private and current == path
            if create:
                current.mkdir(mode=0o700 if restricted else 0o755, exist_ok=True)
            info = current.lstat()
            if (not stat.S_ISDIR(info.st_mode) or info.st_uid != self.owner
                    or info.st_mode & (0o077 if restricted else 0o002)):
                reject_directory(current, info, '目录类型、属主或访问权限不符合要求')
            try:
                require_no_acl(current)
            except TrustCheckError:
                reject_directory(current, info, '目录存在额外 ACL 或无法核验 ACL')
            if info.st_mode & 0o020:
                if current not in self.system_dirs or info.st_gid != 0:
                    reject_directory(current, info, '此目录不允许组写或所属组不是 root')
                if not checked:
                    try:
                        verify_root_group()
                    except (OSError, ValueError, subprocess.SubprocessError):
                        reject_directory(current, info, '无法确认 root 组仅包含特权账号')
                    checked = True
        return path

    def prepare(self):
        self.directory(self.auth_dir, private=True, create=True)
        self.directory(self.state, private=True, create=True)

    def read(self, path, limit, private=False):
        self.directory(path.parent)
        descriptor = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
        with os.fdopen(descriptor, 'rb') as stream:
            info = os.fstat(stream.fileno())
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != self.owner or info.st_nlink != 1
                    or info.st_mode & (0o077 if private else 0o022)):
                raise PermissionError('宿主机文件权限不安全')
            data = stream.read(limit + 1)
            if len(data) > limit:
                raise ValueError('宿主机文件过大')
            return data

    def addresses(self):
        script = self.root / 'usr/local/libexec/mskdsp-vertical-security'
        unit = self.root / 'etc/systemd/system/mskdsp-vertical-security.service'
        try:
            if not os.path.lexists(script) and not os.path.lexists(unit):
                return 'missing', []
            if not self.read(unit, 1024 * 1024):
                return 'error', []
            return 'ready', parse_addresses(self.read(script, 1024 * 1024))
        except (OSError, ValueError):
            return 'error', []

    @contextmanager
    def lock(self, wait=False):
        self.directory(self.state, private=True)
        descriptor = os.open(self.state / 'collector.lock', os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
        with os.fdopen(descriptor, 'r+b') as stream:
            info = os.fstat(stream.fileno())
            if (info.st_uid != self.owner or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                    or info.st_mode & 0o077):
                raise PermissionError('采集锁权限不安全')
            fcntl.flock(stream.fileno(), fcntl.LOCK_EX if wait else fcntl.LOCK_EX | fcntl.LOCK_NB)
            yield

    def gate(self, pending):
        if pending:
            atomic_write(self.blocked, b'1\n')
        else:
            self.blocked.unlink(missing_ok=True)
            sync_directory(self.state)

    def machine_binding(self):
        identity = self.read(self.root / 'etc/machine-id', 64).strip()
        if not re.fullmatch(rb'[0-9a-f]{32}', identity) or identity == b'0' * 32:
            raise PermissionError('本机身份尚未初始化')
        return hashlib.sha256(b'mskdsp/vertical-backup/local/v1/' + identity).hexdigest()

    def interactive_authorization(self):
        self.directory(self.auth_dir, private=True)
        tls = {}
        for field, name in (('ca_pem', 'ca.pem'), ('client_certificate_pem', 'client.pem'),
                            ('client_private_key_pem', 'client.key')):
            tls[field] = self.read(self.auth_dir / name, MAX_AUTH, private=True).decode('ascii')
        # 交互输入无法关闭终端回显时必须立即终止。
        with warnings.catch_warnings():
            warnings.simplefilter('error', GetPassWarning)
            tls['server_name'] = getpass('装置受信证书的服务名或 IP（输入不回显）:')
            password = getpass('客户端密钥口令（无口令直接回车）:')
            if password:
                tls['key_password'] = password
            config = {'version': 1, 'tls': tls}
            for key, label in (('operator', '安全操作员'), ('administrator', '系统管理员')):
                config[key] = {'username': getpass(label + '账号:'), 'password': getpass(label + '密码:')}
        return json.dumps(config, separators=(',', ':')).encode('utf-8')

    def authorize(self, raw):
        config = parse_authorization(raw)
        protocol.tls_context(config)
        with self.lock():
            self.directory(self.auth_dir, private=True)
            # 额外的本机绑定从不写入共享目录。现场同 CA 合法轮换服务端证书时无需重新授权。
            binding = self.machine_binding().encode('ascii')
            content = b'{"local":"' + binding + b'","authorization":' + raw + b'}'
            atomic_write(self.authorization, content)
            self.gate(False)

    def revoke(self):
        with self.lock():
            self.directory(self.auth_dir, private=True)
            self.authorization.unlink(missing_ok=True)
            sync_directory(self.auth_dir)
            self.gate(False)

    def credentials(self):
        try:
            self.directory(self.auth_dir, private=True)
            if os.path.lexists(self.blocked):
                raise protocol.Unauthorized()
            raw = self.read(self.authorization, MAX_AUTH + 128, private=True)
        except FileNotFoundError:
            return None
        document = json.loads(raw.decode('utf-8'), object_pairs_hook=unique_object)
        if (not isinstance(document, dict) or set(document) != {'local', 'authorization'}
                or not isinstance(document['local'], str) or not document['local'].isascii()
                or not hmac.compare_digest(document['local'], self.machine_binding())):
            raise protocol.Unauthorized()
        return document['authorization']

    def maintenance_active(self):
        for name in ('tcp', 'tcp6'):
            try:
                with (self.root / 'proc/net' / name).open('r', encoding='ascii') as stream:
                    if any(has_session(line) for line in stream):
                        return True
            except FileNotFoundError:
                if name == 'tcp':
                    raise
        return False

    def check_available(self):
        if os.path.lexists(self.auth_dir / 'paused') or self.maintenance_active():
            raise Busy()
        # 只探测既有升级锁，立即释放，绝不持锁访问装置或要求升级等待采集。
        try:
            descriptor = os.open(self.root / 'var/lib/mskdsp-update/execution.lock',
                                 os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
        except FileNotFoundError:
            return
        with os.fdopen(descriptor, 'rb') as stream:
            try:
                fcntl.flock(stream.fileno(), fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError as failure:
                raise Busy() from failure
