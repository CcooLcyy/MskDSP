"""一次性采集并发布两条备份路径共用的状态。"""

from __future__ import annotations

import base64
import json
import logging
import ssl
import time

from . import protocol
from .host import BLOCK_REASONS, Busy, atomic_write


MAX_BYTES = 32 * 1024 * 1024
LOG = logging.getLogger(__name__)


def encode(payload):
    return json.dumps(payload, ensure_ascii=False, allow_nan=False, separators=(',', ':')).encode('utf-8')


def read_device(host):
    try:
        credentials = host.credentials()
        if credentials is None:
            return 'unconfigured', {}, {}
        host.check_available()
        # 先在装置锁外准备两角色共用的 TLS 参数，前台无需等待本机套件查询。
        context = protocol.tls_context(credentials, for_collection=True)
    except Busy:
        return 'busy', {}, {}
    except (protocol.Unauthorized, OSError, ValueError, RecursionError):
        return 'unauthorized', {}, {}
    try:
        # 两次握手、角色切换和最后一次断开都在同一把装置锁内，发布快照时已释放。
        with host.device_session():
            tables, certificates = protocol.collect(credentials, context, host.gate, host.check_available)
        return 'ready', tables, certificates
    except Busy:
        return 'busy', {}, {}
    except (protocol.Unauthorized, ssl.SSLCertVerificationError) as error:
        reason = error.reason if isinstance(error, protocol.Unauthorized) else 'tls_certificate_failed'
        host.gate(True, reason)
        LOG.warning('%s', BLOCK_REASONS[reason])
        return 'unauthorized', {}, {}
    except OSError:
        return 'unavailable', {}, {}
    except ValueError:
        return 'error', {}, {}


def base64_text(raw):
    return base64.b64encode(raw).decode('ascii')


def collect_once(host):
    with host.lock():
        host.directory(host.conf)
        addresses = host.addresses()
        try:
            state, tables, certificates = read_device(host)
        except Exception:
            # 第三方库异常可能含未经筛选的账号或证书文字。仍应发布地址与失败状态。
            LOG.error('纵密只读采集异常，本轮装置数据不可用')
            state, tables, certificates = 'error', {}, {}
        current = host.addresses()
        if current != addresses:
            state = 'error'
        result = {'version': 1, 'captured_at': int(time.time()), 'address_state': current[0],
                  'addresses': current[1], 'device_state': state, 'tables': {}, 'certificates': []}
        if state == 'ready':
            result['tables'] = {kind: base64_text(tables[kind]) for kind in protocol.TABLE_FILES}
            result['certificates'] = [{'name': name, 'data': base64_text(data)}
                                      for name, data in sorted(certificates.items())]
        payload = encode(result)
        if len(payload) > MAX_BYTES:
            result.update(device_state='error', tables={}, certificates=[])
            payload = encode(result)
            LOG.error('纵密采集结果超出共享文件上限，保留上次成功资料')
        if result['device_state'] == 'ready':
            atomic_write(host.state / 'last-good.json', payload)
        annotate = host.annotate_vertical_reason if result['device_state'] == 'unauthorized' else None
        atomic_write(host.conf / 'vertical-backup.json', payload, before_publish=annotate)
        LOG.info('纵密备份状态已发布，地址=%s，装置=%s，字节数=%d',
                 result['address_state'], result['device_state'], len(payload))
        return result


def status(host):
    data = json.loads(host.read(host.conf / 'vertical-backup.json', MAX_BYTES, private=True))
    addresses = data['address_state']
    device = data['device_state']
    timestamp = data['captured_at']
    if (data['version'] != 1 or type(timestamp) is not int or addresses not in ('ready', 'missing', 'error')
            or device not in ('ready', 'unconfigured', 'unauthorized', 'unavailable', 'busy', 'error')):
        raise ValueError('采集状态无效')
    return {'captured_at': timestamp, 'address_state': addresses, 'device_state': device,
            'fresh': -60 <= int(time.time()) - timestamp <= 900}
