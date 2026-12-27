"""合并直连登录与平台确认。只处理受信管道已经交付的数据，不与纵密通信。"""

import re
import time

from .protocol import require


ROLES = ('administrator', 'operator')
MAX_VERSION = (1 << 64) - 1
MAX_AHEAD_MS = 5 * 60 * 1000  # 最多允许一个定时采集周期的时钟偏差。
FIELDS = {'id', 'base_revision', 'verified_at_ms', 'username', 'login_digest'}


def validate_marker(marker):
    require(isinstance(marker, list) and len(marker) == 4 and all(type(n) is int and n >= 0 for n in marker))


def _validate_roles(data, config, *, incoming):
    latest = time.time_ns() // 1_000_000 + MAX_AHEAD_MS if incoming else (1 << 63) - 1
    ids = set()
    for role in ROLES:
        account = data[role]
        if account is None:
            continue
        require(isinstance(account, dict) and set(account) == (FIELDS if incoming else FIELDS | {'marker'}))
        identifier = account['id']
        require(isinstance(identifier, str) and re.fullmatch(r'[a-f0-9]{32}', identifier) and identifier not in ids)
        ids.add(identifier)
        require(type(account['base_revision']) is int and 0 <= account['base_revision'] <= MAX_VERSION)
        require(type(account['verified_at_ms']) is int and 0 < account['verified_at_ms'] <= latest)
        require(account['username'] == config[role]['username'])
        require(isinstance(account['login_digest'], str) and re.fullmatch(r'[0-9A-F]{64}', account['login_digest']))
        if not incoming and account['marker'] is not None:
            validate_marker(account['marker'])
    require(not incoming or ids)


def _superseded(account, platform):
    return (platform['revision'] > account['base_revision']
            and (not platform['verified_at_ms'] or platform['verified_at_ms'] > account['verified_at_ms']))


def validate_saved(data, config, record):
    require(isinstance(data, dict) and set(data) == {'cloud_bound', *ROLES} and type(data['cloud_bound']) is bool)
    _validate_roles(data, config, incoming=False)
    for role in ROLES:
        require(data[role] is None or not _superseded(data[role], record[role]))


def platform_confirmed_after_pause(saved, marker, role):
    pause, record = saved['pause'], saved['record']
    return (pause is not None and marker == pause['marker']
            and (record['generation'] > pause['generation']
                 or (record['generation'] == pause['generation'] and record[role]['revision'] > pause[role])))


def _empty_record(device_id, generation):
    # 直连登录没有平台版本。不能用本机序号填充平台版本，阻挡随后真正的失效或换机通知。
    return {'device_id': device_id, 'generation': generation,
            **{role: {'revision': 0, 'verified_at_ms': 0, 'username': '', 'login_digest': ''} for role in ROLES}}


def merge(registration, document, marker, packet):
    require(isinstance(packet, dict)
            and set(packet) == {'device_id', 'registration_revision', 'generation', *ROLES})
    require(packet['device_id'] == registration.device_id and type(packet['registration_revision']) is int
            and packet['registration_revision'] == registration.revision)
    generation = packet['generation']
    require(type(generation) is int and 0 < generation <= MAX_VERSION)
    _validate_roles(packet, document['authorization'], incoming=True)
    previous = document.get('verified')
    if previous:
        require(generation >= previous['record']['generation'])
        if generation > previous['record']['generation']:
            previous = None
    record = previous['record'] if previous else _empty_record(registration.device_id, generation)
    same_binding = not previous or registration.binding == previous['binding']
    # 令牌轮换时只保留平台版本比较依据。未重新确认的另一角色不能参加采集。
    local = {'administrator': None, 'operator': None, 'cloud_bound': same_binding}
    if previous and same_binding and 'direct' in previous:
        local.update(previous['direct'])
    for role in ROLES:
        new = packet[role]
        if new is None:
            continue
        old = local[role]
        if old and old['id'] == new['id']:
            # 重送使用首次接收时的暂停标记，不能因平台补传或回执丢失获得第二次放行。
            require(all(old[key] == new[key] for key in FIELDS))
            continue
        if old:
            require(new['verified_at_ms'] > old['verified_at_ms'])
        platform = record[role]
        observed = marker
        if not platform['verified_at_ms']:
            require(new['base_revision'] >= platform['revision'])
        elif new['verified_at_ms'] <= platform['verified_at_ms']:
            # 平台先到的相同登录沿用平台的暂停条件，不把旧记录重新标为本轮验证。
            require(local['cloud_bound'] and new['verified_at_ms'] == platform['verified_at_ms']
                    and new['login_digest'] == platform['login_digest'])
            if marker and not platform_confirmed_after_pause(previous, marker, role):
                observed = None
        local[role] = {**new, 'marker': observed}
    validate_saved(local, document['authorization'], record)
    return {'record': record, 'binding': registration.binding, 'direct': local,
            'pause': previous['pause'] if previous and same_binding else None}


def reconcile(previous, updated):
    """保留仍比平台新的直连登录，同代台账的明确失效和下一代换机始终生效。"""
    if not previous or 'direct' not in previous or updated['record']['generation'] != previous['record']['generation']:
        return updated
    local = dict(previous['direct'])
    local['cloud_bound'] = True
    for role in ROLES:
        account = local[role]
        if not account:
            continue
        platform = updated['record'][role]
        # 平台保存时间可能被截短。同一次登录的回执不能改写直连的验证时间或暂停标记。
        if _superseded(account, platform) or updated['binding'] != previous['binding']:
            local[role] = None
    # 换机停用只能确认一次真实的清空。迟到的同代空消息不得丢掉换机后的新登录。
    if updated['record']['generation'] > 1 and all(not updated['record'][r]['revision'] for r in ROLES):
        require(not any(local[r] for r in ROLES))
    return {**updated, 'direct': local}


def effective(saved, role):
    local = saved.get('direct')
    if local and (local[role] or not local['cloud_bound']):
        return local[role]
    return saved['record'][role]
