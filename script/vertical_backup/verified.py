"""同步本机已经验证过的角色。此入口只读写宿主机文件，不登录装置。"""

from __future__ import annotations

from contextlib import ExitStack
from dataclasses import dataclass
import hashlib
import hmac
import ipaddress
import json
import logging
import os
import re
import stat
import time

from update.lower_update_task import require_no_acl

from . import direct, protocol
from .direct import MAX_AHEAD_MS, MAX_VERSION, ROLES
from .host import MAX_BOUND_AUTH, atomic_write, unique_object
from .protocol import require


MAX_PACKET = 4096
LOG = logging.getLogger(__name__)


class Paused(Exception):
    """现场设置或装置状态禁止自动修改。"""


class Pending(Exception):
    """目标机尚未保存备案或自动采集资料。"""


@dataclass(frozen=True, repr=False)
class Registration:
    device_id: str
    revision: int
    binding: str
    stamp: list


def _present(path):
    # 仅把明确不存在视为未设置。拒绝访问等异常不能被误判为没有暂停。
    try:
        path.lstat()
        return True
    except FileNotFoundError:
        return False


def _stamp(info):
    return [info.st_dev, info.st_ino, info.st_mtime_ns, info.st_ctime_ns]


def _private(system, path):
    system.directory(path.parent)
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode) and stat.S_IMODE(info.st_mode) == 0o600
            and info.st_uid == system.owner and info.st_nlink == 1)
    require_no_acl(path)
    return _stamp(info)


def _check_network(network):
    # 仅核对 PlatformAccessStore 的可选字段，不执行网络脚本或改变路由。
    interface, gateway, dns = network['interface_name'], network['gateway'], network['dns_servers']
    require(isinstance(interface, str) and isinstance(gateway, str) and isinstance(dns, list))
    if not interface:
        require(not gateway and not dns)
        return
    require(re.fullmatch(r'eth0\.10[1-8]', interface) and len(dns) <= 8 and len(set(dns)) == len(dns))
    for value in [gateway, *dns]:
        require(isinstance(value, str))
        address = ipaddress.IPv4Address(value)
        require(str(address) == value and 0 < int(address) < 0xe0000000 and int(address) >> 24 != 127)


def _registration(system):
    path = system.conf / 'platform_access.json'
    original = _private(system, path)
    stored = json.loads(system.read(path, 64 * 1024, private=True).decode('utf-8'),
                        object_pairs_hook=unique_object)
    require(original == _private(system, path))
    require(type(stored['schema_version']) is int and stored['schema_version'] == 1)
    require(type(stored['revision']) is int and 0 < stored['revision'] <= MAX_VERSION)
    require(type(stored['enabled']) is bool and type(stored['ssh_enabled']) is bool)
    require(type(stored['ssh_port']) is int and 1 <= stored['ssh_port'] <= 65535)
    if 'network_config' in stored:
        _check_network(stored['network_config'])
    identity, token = stored['device_id'], stored['device_token']
    require(isinstance(identity, str) and re.fullmatch(r'[A-Za-z0-9._-]{0,128}', identity))
    require(isinstance(token, str) and re.fullmatch(r'[!-~]{0,4096}', token))
    if not identity or not token:
        require(not stored['enabled'])
        raise Pending()
    # 与 DSP 本机备份一致。允许关闭主动接入，但不能缺少身份或复用旧令牌下的登录资料。
    binding = hashlib.sha256((identity + '\0' + token).encode('ascii')).hexdigest()
    return Registration(identity, stored['revision'], binding, original)


def _block(system):
    try:
        if _present(system.revoked) or _present(system.auth_dir / 'paused'):
            raise Paused()
        if not _present(system.blocked):
            return None
        # 不能使用面向展示的 block_reason()。它会把损坏、未知标记也显示为旧版认证失败。
        marker = _private(system, system.blocked)
        raw = system.read(system.blocked, 64, private=True)
        require(marker == _private(system, system.blocked) and 0 < marker[2] <= time.time_ns())
        require(raw in (b'credentials_rejected\n', b'authentication_failed\n'))
        return marker
    except (OSError, ValueError):
        raise Paused() from None


def _validate(record, identity, config, *, incoming=False):
    require(isinstance(record, dict) and set(record) == {'device_id', 'generation', *ROLES})
    require(record['device_id'] == identity)
    require(type(record['generation']) is int and 0 < record['generation'] <= MAX_VERSION)
    latest = time.time_ns() // 1_000_000 + MAX_AHEAD_MS if incoming else (1 << 63) - 1
    valid_times = True
    for role in ROLES:
        account = record[role]
        require(isinstance(account, dict)
                and set(account) == {'revision', 'verified_at_ms', 'username', 'login_digest'})
        revision, timestamp = account['revision'], account['verified_at_ms']
        require(type(revision) is int and 0 <= revision <= MAX_VERSION)
        if account['username'] == account['login_digest'] == '':
            valid_times &= type(timestamp) is int and timestamp == 0
        else:
            require(revision and account['username'] == config[role]['username'])
            require(isinstance(account['login_digest'], str) and re.fullmatch(r'[0-9A-F]{64}', account['login_digest']))
            valid_times &= type(timestamp) is int and 0 < timestamp <= latest
    require(incoming or valid_times)
    return valid_times


def _previous(document, identity):
    config = document['authorization']
    require(isinstance(config, dict) and type(config.get('version')) is int)
    if config['version'] == 1:
        raise Paused()
    require(config['version'] == 2 and set(config) == {'version', 'tls', *ROLES})
    protocol.validate_accounts_config(config)
    if 'verified' not in document:
        return None
    saved = document['verified']
    require(isinstance(saved, dict) and set(saved) in (
        {'record', 'pause', 'binding'}, {'record', 'pause', 'binding', 'direct'}))
    require(isinstance(saved['binding'], str) and re.fullmatch(r'[0-9a-f]{64}', saved['binding']))
    _validate(saved['record'], identity, config)
    if 'direct' in saved:
        direct.validate_saved(saved['direct'], config, saved['record'])
    pause = saved['pause']
    if pause is not None:
        require(isinstance(pause, dict) and set(pause) == {'marker', 'generation', *ROLES})
        direct.validate_marker(pause['marker'])
        require(all(type(pause[k]) is int and 0 <= pause[k] <= MAX_VERSION for k in ('generation', *ROLES)))
    return saved


def _eligible(saved, marker):
    now = time.time_ns()
    for role in ROLES:
        account = direct.effective(saved, role)
        if account is None or ('direct' in saved and not account['verified_at_ms']):
            return False
        when = account['verified_at_ms'] * 1_000_000
        if when > now:
            return False
        if marker is None:
            continue
        # DSP 时钟稍慢时，仅比较毫秒时间会错误地放行旧登录。每个角色必须对应同一次暂停。
        if when <= marker[2]:
            return False
        if 'marker' in account:
            if account['marker'] != marker:
                return False
        elif not direct.platform_confirmed_after_pause(saved, marker, role):
            return False
    return True


def credentials(system, document, recovering):
    """显式失效、换机不齐、身份变化或未知暂停时，严禁回退到部署值。"""
    try:
        registration = _registration(system)
        saved = _previous(document, registration.device_id)
        require(saved is not None and hmac.compare_digest(saved['binding'], registration.binding))
        record = saved['record']
        marker = _block(system) if recovering else None
        require((not recovering or marker is not None) and _eligible(saved, marker))
        config = dict(document['authorization'])
        for role in ROLES:
            account = direct.effective(saved, role)
            if account['verified_at_ms']:
                config[role] = {name: account[name] for name in ('username', 'login_digest')}
            else:
                require('direct' not in saved and record['generation'] == 1 and account['revision'] == 0)
        return config
    except (KeyError, OSError, ValueError, TypeError, Paused, Pending):
        raise protocol.Unauthorized() from None


def _target(system):
    system.directory(system.auth_dir, private=True)
    marker = _block(system)
    if not _present(system.authorization) or not _present(system.conf / 'platform_access.json'):
        raise Pending()
    original = _private(system, system.authorization)
    document = system._bound_document()
    require(original == _private(system, system.authorization))
    registration = _registration(system)
    _previous(document, registration.device_id)
    return registration, document, marker, original


def _disables_only(record, previous):
    # 异常时间不能抬高可用账号的版本，也不能让旧代或已明确失效的资料继续登录。
    generation = record['generation']
    replaced = generation > (previous['generation'] if previous else 1)
    changed = replaced
    safe = {'device_id': record['device_id'], 'generation': generation}
    for role in ROLES:
        missing = {'revision': 0, 'verified_at_ms': 0, 'username': '', 'login_digest': ''}
        prior = previous[role] if previous and not replaced else missing
        account = record[role]
        require(account['revision'] >= prior['revision'])
        if (not account['username'] and type(account['verified_at_ms']) is int
                and account['verified_at_ms'] == 0 and account['revision'] > prior['revision']):
            safe[role] = {**missing, 'revision': account['revision']}
            changed = True
        else:
            safe[role] = prior
    require(changed)
    return safe


def _merge(registration, document, marker, record):
    valid = _validate(record, registration.device_id, document['authorization'], incoming=True)
    saved = document.get('verified')
    previous = saved['record'] if saved else None
    require(not previous or record['generation'] >= previous['generation'])
    if not valid:
        record = _disables_only(record, previous)
    if previous and record['generation'] == previous['generation']:
        for role in ROLES:
            old, new = previous[role], record[role]
            require(new == old or new['revision'] > old['revision'])
            # 未到达的预存时间可由更高版本纠正，同版本仍要求内容完全一致。
            if new['verified_at_ms'] and old['verified_at_ms'] * 1_000_000 <= time.time_ns():
                require(new['verified_at_ms'] >= old['verified_at_ms'])
        if record == previous:
            # 令牌轮换后可确认原有同设备资料，原状态重放不为新的拒绝创建放行条件。
            return direct.reconcile(saved, {**saved, 'binding': registration.binding})
    pause = None
    if marker:
        if saved and saved['pause'] and saved['pause']['marker'] == marker:
            pause = saved['pause']
        else:
            # 首次收到新状态时固定旧版本。分角色更新期间不能把先更新的角色算入下限。
            pause = {'marker': marker, 'generation': previous['generation'] if previous else 0}
            pause.update({role: previous[role]['revision'] if previous else 0 for role in ROLES})
    return direct.reconcile(saved, {'record': record, 'pause': pause, 'binding': registration.binding})


def _receive(system, stream, pins, direct_mode):
    with system.lock(timeout=2):
        initial = _target(system)
        registration, first, _, auth_stamp = initial
        # 保留旧文件描述符，避免撤销后立即重建的同内容文件复用旧 inode。
        for path, stamp in ((system.conf / 'platform_access.json', registration.stamp),
                            (system.authorization, auth_stamp)):
            fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
            pins.callback(os.close, fd)
            require(_stamp(os.fstat(fd)) == stamp)
    # 证书只校验一次，发布前严格核对原有自动资料未改变。
    protocol.tls_context(first['authorization'])
    # 不持锁等待上位机发送资料，防止中途断开或迟迟未发送影响前台和后台。
    ready = 'MSKDSP_DIRECT_READY_V1' if direct_mode else 'MSKDSP_VERIFIED_READY_V1'
    print(ready, registration.device_id, sep='\n', flush=True)
    raw = stream.read(MAX_PACKET + 1)
    require(len(raw) <= MAX_PACKET and raw.endswith(b'\n') and raw.count(b'\n') == 1 and b'\r' not in raw)
    record = json.loads(raw.decode('utf-8'), object_pairs_hook=unique_object)
    with system.lock(timeout=2):
        snapshot = _target(system)
        require(snapshot == initial)
        current, document, marker, _ = snapshot
        merge = direct.merge if direct_mode else _merge
        updated = merge(current, document, marker, record)
        if updated != document.get('verified'):
            payload = json.dumps({**document, 'verified': updated}, separators=(',', ':')).encode('ascii')
            require(len(payload) <= MAX_BOUND_AUTH)

            def recheck(_fd):
                require(_target(system) == snapshot)

            atomic_write(system.authorization, payload, before_publish=recheck)
        if direct_mode:
            # 分角色确认以落盘后的资料为准。保持原暂停文件，真正采集仍须通过维护锁。
            actual, stored, blocked, _ = _target(system)
            require(actual == current and stored == {**document, 'verified': updated} and blocked == marker)
            return 'applied' if _eligible(updated, marker) else 'stored'
        if (record['generation'] > 1 and all(record[role]['revision'] == 0 for role in ROLES)
                and updated['record'] == record):
            # 等锁、等首次验证和明确停用不能共用回执。重放也须确认同一绑定已持久化。
            actual, stored, _, _ = _target(system)
            require(actual == current and stored.get('verified') == updated)
            return 'disabled'
        if not _eligible(updated, marker) or not all(direct.effective(updated, r)['verified_at_ms'] for r in ROLES):
            return 'pending'
        return 'applied'


def receive(system, stream, *, direct_mode=False):
    try:
        with ExitStack() as pins:
            state = _receive(system, stream, pins, direct_mode)
    except (BlockingIOError, Pending):
        state = 'pending'
    except Paused:
        state = 'paused'
    except Exception:
        # 丢弃解析、文件和证书异常，不回传账号、设备令牌、报文、资料路径或异常文字。
        state = 'stale'
    if direct_mode:
        LOG.debug('纵密采集直连验证资料同步结束，结果=%s，未触发装置登录', state)
    else:
        LOG.debug('纵密采集角色状态同步结束，结果=%s，未触发装置登录', state)
    return state
