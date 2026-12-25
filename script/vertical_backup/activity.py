"""只读观察 DSP 本机及现场转发的纵密维护连接。"""

import ipaddress
import logging
from pathlib import Path
import sys
from time import monotonic

from .protocol import ENDPOINT


LOG = logging.getLogger(__name__)
MAX_BYTES = 4 * 1024 * 1024
MAX_LINE = 4096
MAX_SECONDS = 0.2


def _ipv4(address):
    ip = ipaddress.ip_address(address)
    return str(ip.ipv4_mapped or ip) if ip.version == 6 else str(ip)


def _tcp_keys(endpoint):
    # 内核按主机字节序逐个显示 32 位字，包括 IPv4 映射地址的前缀。
    address, port = endpoint
    packed = ipaddress.IPv4Address(address).packed
    keys = set()
    for raw in (packed, b'\0' * 10 + b'\xff\xff' + packed):
        words = (int.from_bytes(raw[i:i + 4], sys.byteorder) for i in range(0, len(raw), 4))
        keys.add(''.join(f'{word:08X}' for word in words) + f':{port:04X}')
    return keys


TARGETS = _tcp_keys(ENDPOINT)
TARGET_PORT = f'dport={ENDPOINT[1]}'


def _tcp_active(line, own):
    fields = line.split(None, 4)
    if not fields or fields[0] == 'sl':
        return False
    if len(fields) < 4:
        raise ValueError('内核 TCP 记录不完整')
    return (fields[3] in ('01', '02', '03') and fields[2].upper() in TARGETS
            and fields[1].upper() not in own)


def has_session(text):
    """兼容已有本机 TCP 表检查入口。"""
    return any(_tcp_active(line, ()) for line in text.splitlines() if len(line.split(None, 3)) >= 4)


def _forward_active(line, own):
    # nf_conntrack 比旧表多两个地址族字段。只看第一组四元组，回包已受 SNAT 影响。
    fields = line.split(None, 10)
    if fields and fields[0] in ('ipv4', 'ipv6'):
        fields = fields[2:]
    if fields[:2] != ['tcp', '6']:
        return False
    if len(fields) < 4:
        raise ValueError('连接跟踪记录不完整')
    if fields[3] not in ('ESTABLISHED', 'SYN_SENT', 'SYN_RECV', 'SYN_SENT2'):
        return False
    if len(fields) < 8 or not (fields[4].startswith('src=') and fields[5].startswith('dst=')
                               and fields[6].startswith('sport=') and fields[7].startswith('dport=')):
        raise ValueError('连接跟踪端点不完整')
    if fields[7] != TARGET_PORT or _ipv4(fields[5][4:]) != ENDPOINT[0]:
        return False
    return own is None or (_ipv4(fields[4][4:]), int(fields[6][6:])) != own


def maintenance_active(root: Path, own_socket=None) -> bool:
    """发现其他维护连接或无法可靠检查时让行，不启用内核功能、不探测对端。"""
    deadline = monotonic() + MAX_SECONDS
    budget = MAX_BYTES
    own = None
    try:
        if own_socket is not None:
            address, port = own_socket.getsockname()[:2]
            own = (_ipv4(address), port)
            if own[0] == '0.0.0.0' or not 0 < port <= 65535:
                raise ValueError('采集连接尚未绑定本机端点')
        own_keys = _tcp_keys(own) if own else ()
        for name in ('tcp', 'tcp6', 'nf_conntrack', 'ip_conntrack'):
            try:
                stream = (root / 'proc/net' / name).open(encoding='ascii')
            except FileNotFoundError:
                if name == 'tcp':
                    raise
                continue
            check, excluded = (_tcp_active, own_keys) if name in ('tcp', 'tcp6') else (_forward_active, own)
            with stream:
                while True:
                    line = stream.readline(MAX_LINE + 1)
                    budget -= len(line)
                    if len(line) > MAX_LINE or budget < 0 or monotonic() >= deadline:
                        LOG.warning('纵密维护连接检查超出本轮预算，已避让采集')
                        return True
                    if not line:
                        break
                    if check(line, excluded):
                        LOG.info('检测到活动的纵密维护连接，已避让采集')
                        return True
    except (OSError, ValueError, TypeError):
        LOG.warning('无法确认纵密维护连接状态，已避让本轮采集')
        return True
    return False
