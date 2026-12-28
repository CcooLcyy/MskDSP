"""宿主机信任边界、私有文件发布和维护避让。"""

from __future__ import annotations

from contextlib import contextmanager, ExitStack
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
from time import CLOCK_BOOTTIME, clock_gettime_ns, monotonic, sleep
import warnings

from update.lower_update_task import TrustCheckError, require_no_acl, verify_root_group

from . import activity, protocol, provision
from .activity import has_session
from .protocol import Busy


MAX_AUTH = 1024 * 1024
MAX_BOUND_AUTH = MAX_AUTH + 8192
KEYS = ('TARGET_DEVICE', 'LOCAL_RTU_ADDRESS', 'LOCAL_SECURITY_ADDRESS', 'LOCAL_GATEWAY_ADDRESS',
        'REMOTE_RTU_ADDRESS', 'REMOTE_SECURITY_ADDRESS', 'REMOTE_GATEWAY_ADDRESS')


BLOCK_REASONS = {
    # 保留旧版暂停标记的含义，升级后不能据此推断具体失败原因。
    'authentication_failed': '纵密认证未通过或结果不确定，已暂停自动认证',
    'tls_certificate_failed': '纵密 TLS 证书校验失败，已暂停自动认证，请核对证书和设备时间',
    'tls_handshake_failed': '纵密 TLS 握手失败，已暂停自动认证，请核对装置信任配置',
    'credentials_rejected': '纵密装置拒绝登录，已暂停自动认证，请核对采集身份',
    'account_locked': '纵密装置报告账号锁定，已暂停自动认证，请联系管理员处理',
    'authentication_uncertain': '纵密登录应答或身份确认结果不确定，已暂停自动认证，请核对装置状态',
    'license_required': '纵密要求激活，请在纵密工作台处理厂商 License，采集器不会申请或导入',
    'password_expired': '纵密密码已到期，请在纵密工作台处理，采集器不会修改密码',
}

# 仅向当前目标的上位机报告明确的暂停原因。旧标记和新增本机提示都不能自动对外公开。
DIAGNOSTIC_REASONS = frozenset({
    'tls_certificate_failed', 'tls_handshake_failed', 'credentials_rejected', 'account_locked',
    'authentication_uncertain', 'license_required', 'password_expired',
})


def boottime_ns():
    return clock_gettime_ns(CLOCK_BOOTTIME)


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


def sync_directory(path):
    fd = os.open(path, os.O_DIRECTORY | os.O_RDONLY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def atomic_write(path, payload, mode=0o600, *, replace=True, before_publish=None):
    descriptor, temporary = tempfile.mkstemp(dir=path.parent, prefix='.' + path.name + '.tmp.')
    try:
        with os.fdopen(descriptor, 'wb') as stream:
            os.fchmod(stream.fileno(), mode)
            stream.write(payload)
            stream.flush()
            if before_publish is not None:
                before_publish(stream.fileno())
            os.fsync(stream.fileno())
        if replace:
            os.replace(temporary, path)
        else:
            # 自动补缺时不允许覆盖最终检查后才出现的现场文件。
            os.link(temporary, path)
            os.unlink(temporary)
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
        self.unit_dir = root / 'etc/systemd/system'
        self.authorization = self.auth_dir / 'authorization.json'
        self.revoked = self.auth_dir / 'revoked'
        self.blocked = self.state / 'authentication.blocked'
        # 服务单元目录单独限制组写模式，不纳入通用的系统目录名单。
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
                if current == self.unit_dir:
                    if stat.S_IMODE(info.st_mode) != 0o775:
                        reject_directory(current, info, 'systemd 服务目录允许组写时权限必须为 0775')
                elif current not in self.system_dirs:
                    reject_directory(current, info, '此目录不允许组写')
                if info.st_gid != 0:
                    reject_directory(current, info, '组写目录的所属组不是 root')
                if not checked:
                    try:
                        verify_root_group()
                    except (OSError, ValueError, subprocess.SubprocessError):
                        reject_directory(current, info, '无法确认 root 组仅包含特权账号')
                    checked = True
                if current == self.unit_dir:
                    logging.debug('纵密采集已核验 systemd 服务目录 %s 的 root 组写权限，保留 0775', current)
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
        unit = self.unit_dir / 'mskdsp-vertical-security.service'
        try:
            if not os.path.lexists(script) and not os.path.lexists(unit):
                return 'missing', []
            if not self.read(unit, 1024 * 1024):
                return 'error', []
            return 'ready', parse_addresses(self.read(script, 1024 * 1024))
        except (OSError, ValueError):
            return 'error', []

    @contextmanager
    def lock(self, wait=False, *, timeout=0):
        self.directory(self.state, private=True)
        descriptor = os.open(self.state / 'collector.lock', os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
        with os.fdopen(descriptor, 'r+b') as stream:
            info = os.fstat(stream.fileno())
            if (info.st_uid != self.owner or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                    or info.st_mode & 0o077):
                raise PermissionError('采集锁权限不安全')
            deadline = monotonic() + timeout if timeout else None
            while True:
                try:
                    fcntl.flock(stream.fileno(), fcntl.LOCK_EX if wait else fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    if deadline is None or (remaining := deadline - monotonic()) <= 0:
                        raise
                    sleep(min(remaining, 0.05))
            yield

    def gate(self, pending, reason='authentication_uncertain'):
        if pending:
            if reason not in BLOCK_REASONS:
                raise ValueError('认证暂停原因无效')
            atomic_write(self.blocked, (reason + '\n').encode('ascii'))
        else:
            self.blocked.unlink(missing_ok=True)
            sync_directory(self.state)

    def block_reason(self):
        try:
            value = self.read(self.blocked, 64, private=True).decode('ascii').removesuffix('\n')
        except (OSError, ValueError):
            return 'authentication_failed'
        return value if value in BLOCK_REASONS else 'authentication_failed'

    def annotate_vertical_reason(self, descriptor):
        # 仅在原子替换前操作临时文件的描述符，诊断不会进入 JSON，也不修改上一轮结果。
        try:
            reason = self.block_reason()
            if reason in DIAGNOSTIC_REASONS:
                os.setxattr(descriptor, 'user.mskdsp.vertical_reason', reason.encode('ascii'))
        except Exception:
            logging.debug('本轮纵密暂停原因不可用，仍发布原采集状态')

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

    def _save(self, raw, *, replace=True):
        if len(raw) > MAX_AUTH:
            raise ValueError('采集资料过大')
        self.directory(self.auth_dir, private=True)
        # 本机绑定不会写入共享目录，调度业务备份也不携带采集身份。
        binding = self.machine_binding().encode('ascii')
        content = b'{"local":"' + binding + b'","authorization":' + raw + b'}'
        atomic_write(self.authorization, content, replace=replace)

    def provision_status(self):
        self.directory(self.auth_dir, private=True)
        self.directory(self.state, private=True)
        if any(os.path.lexists(path) for path in (self.blocked, self.revoked, self.auth_dir / 'paused')):
            return 'paused'
        if not os.path.lexists(self.authorization):
            self.machine_binding()
            return 'needed'
        try:
            return 'existing' if self.credentials() is not None else 'paused'
        except (protocol.Unauthorized, OSError, ValueError, RecursionError):
            return 'paused'

    def provision(self, raw):
        # 探测与投递之间允许管理员修改资料。只在持锁复核后补缺，不能重置认证暂停。
        with self.lock(timeout=2):
            status = self.provision_status()
            if status != 'needed':
                return status
            prepared = provision.convert(parse_authorization(raw))
            status = self.provision_status()
            if status != 'needed':
                return status
            try:
                self._save(prepared, replace=False)
            except FileExistsError:
                return self.provision_status()
            logging.info('已自动准备本机纵密只读采集资料')
            return 'prepared'

    def authorize(self, raw):
        config = parse_authorization(raw)
        if not isinstance(config, dict) or config.get('version') != 1:
            raise ValueError('现场专用资料格式错误')
        protocol.tls_context(config)
        with self.lock():
            self._save(raw)
            self.revoked.unlink(missing_ok=True)
            sync_directory(self.auth_dir)
            self.gate(False)

    def revoke(self):
        with self.lock():
            self.directory(self.auth_dir, private=True)
            atomic_write(self.revoked, b'1\n')
            self.authorization.unlink(missing_ok=True)
            sync_directory(self.auth_dir)
            self.gate(False)

    def credentials(self):
        try:
            self.directory(self.auth_dir, private=True)
            if os.path.lexists(self.revoked):
                return None
            return self._bound_credentials(recovering=os.path.lexists(self.blocked))
        except FileNotFoundError:
            # 旧设备可能仅剩认证暂停文件，缺少授权不能掩盖原来的暂停诊断。
            if os.path.lexists(self.blocked):
                raise protocol.Unauthorized() from None
            return None

    def _bound_document(self):
        raw = self.read(self.authorization, MAX_BOUND_AUTH, private=True)
        document = json.loads(raw.decode('utf-8'), object_pairs_hook=unique_object)
        if (not isinstance(document, dict) or set(document) not in (
                {'local', 'authorization'}, {'local', 'authorization', 'verified'})
                or ('verified' not in document and len(raw) > MAX_AUTH + 128)
                or not isinstance(document['local'], str) or not document['local'].isascii()
                or not hmac.compare_digest(document['local'], self.machine_binding())):
            raise protocol.Unauthorized()
        return document

    def _bound_credentials(self, *, recovering=False):
        document = self._bound_document()
        if 'verified' in document:
            from . import verified
            return verified.credentials(self, document, recovering)
        if recovering:
            raise protocol.Unauthorized()
        return document['authorization']

    def resume_managed(self):
        """仅供管理员确认已完成投运后使用。不会联机、换身份或解除人工暂停。"""
        with self.lock():
            self.directory(self.auth_dir, private=True)
            if os.path.lexists(self.revoked) or os.path.lexists(self.auth_dir / 'paused'):
                raise PermissionError('采集已撤销或处于人工暂停')
            if not os.path.lexists(self.blocked):
                return False
            config = self._bound_credentials()
            if not isinstance(config, dict) or config.get('version') != 2:
                raise PermissionError('仅能恢复本机自动准备的身份')
            protocol.tls_context(config)
            self.check_available()
            self.gate(False)
            return True

    def maintenance_active(self, own_socket=None):
        return activity.maintenance_active(self.root, own_socket)

    def _validate_maintenance_file(self, info):
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != self.owner or stat.S_IMODE(info.st_mode) != 0o600
                or info.st_nlink != 1 or info.st_size != 0):
            raise PermissionError('纵密维护锁文件不安全')

    @contextmanager
    def _maintenance_lock(self, name):
        # 与容器内的维护会话共用同一 inode。只有首次缺失才创建，绝不改写或替换已有对象。
        path = self.conf / name
        with ExitStack() as files:
            try:
                self.directory(self.conf)
                flags = os.O_RDWR | os.O_CLOEXEC | os.O_NONBLOCK | os.O_NOFOLLOW
                try:
                    before = path.lstat()
                except FileNotFoundError:
                    before = None
                    flags |= os.O_CREAT | os.O_EXCL
                else:
                    self._validate_maintenance_file(before)
                descriptor = os.open(path, flags, 0o600)
                files.callback(os.close, descriptor)
                info = os.fstat(descriptor)
                self._validate_maintenance_file(info)
                if before is not None and not os.path.samestat(before, info):
                    raise PermissionError('纵密维护锁文件已变化')
                fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
                require_no_acl(path)
                current = path.lstat()
                self._validate_maintenance_file(current)
                if not os.path.samestat(info, current):
                    raise PermissionError('纵密维护锁文件已变化')
            except BlockingIOError:
                logging.info('前台已请求或正在进行纵密维护，已避让本轮装置读取')
                raise Busy() from None
            except (OSError, ValueError):
                logging.warning('无法安全检查纵密维护锁，已避让本轮装置读取')
                raise Busy() from None
            # 仅锁检查失败属于避让，不能将登录或读取时的异常改判为可重试。
            yield

    def _check_maintenance_intent(self):
        # 前台先持有意向再等待装置锁。后台只试一次并立即释放，不能持有意向访问装置。
        with self._maintenance_lock('.vertical-maintenance.intent'):
            pass

    def _check_direct_deadline(self):
        # 应用重启不会断开宿主机转发的 TCP。获得独占锁后仍核对最后一次直连确认。
        path = self.conf / '.vertical-maintenance.direct'
        try:
            try:
                info = path.lstat()
            except FileNotFoundError:
                return
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != self.owner or info.st_nlink != 1
                    or stat.S_IMODE(info.st_mode) != 0o600 or info.st_size != 57):
                raise PermissionError()
            require_no_acl(path)
            marker = self.read(path, 57, private=True)
            if not os.path.samestat(info, path.lstat()) or not re.fullmatch(rb'[0-9a-f-]{36} [0-9]{20}', marker):
                raise ValueError()
            boot = (self.root / 'proc/sys/kernel/random/boot_id').read_bytes().strip()
            if not re.fullmatch(rb'[0-9a-f-]{36}', boot):
                raise ValueError()
            if boot == marker[:36] and boottime_ns() < int(marker[37:]):
                logging.info('直连纵密的最后一次维护保护仍有效，本轮让行')
                raise Busy()
        except (OSError, ValueError):
            logging.warning('无法安全检查直连维护保护期限，已避让本轮装置读取')
            raise Busy() from None

    @contextmanager
    def device_session(self):
        with self._maintenance_lock('.vertical-maintenance.lock'):
            self._check_direct_deadline()
            self._check_maintenance_intent()
            yield

    def check_available(self, own_socket=None):
        self._check_maintenance_intent()
        if os.path.lexists(self.auth_dir / 'paused') or self.maintenance_active(own_socket):
            raise Busy()
        # 只探测既有升级锁，立即释放，绝不持锁访问装置或要求升级等待采集。
        try:
            with ExitStack() as files:
                try:
                    descriptor = os.open(self.root / 'var/lib/mskdsp-update/execution.lock',
                                         os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
                except FileNotFoundError:
                    return
                files.callback(os.close, descriptor)
                if not stat.S_ISREG(os.fstat(descriptor).st_mode):
                    raise PermissionError('升级锁文件类型不安全')
                fcntl.flock(descriptor, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except BlockingIOError:
            raise Busy() from None
        except OSError:
            logging.warning('无法安全检查升级锁，已避让本轮装置读取')
            raise Busy() from None
