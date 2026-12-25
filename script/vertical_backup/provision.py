"""只在受信上位机完成部署后导入采集资料，不访问纵密装置。"""

import base64
import hashlib
import json
import re
import ssl
import subprocess

from . import protocol
from .protocol import require


def _decode(value):
    require(isinstance(value, str) and value.isascii() and value)
    return base64.b64decode(value, validate=True)


def _client_identity(archive, unlock):
    # 配套客户端身份在内存解包，标准错误、口令和私钥均不进入日志或命令行。
    require(isinstance(unlock, str) and re.fullmatch(r'[!-~]{1,128}', unlock))
    with protocol.memory_file(unlock + '\n') as source:
        fd = int(source.rsplit('/', 1)[-1])
        result = subprocess.run(
            ['/usr/bin/openssl', 'pkcs12', '-nodes', '-passin', f'fd:{fd}'],
            input=_decode(archive), pass_fds=(fd,), stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            env={'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'}, timeout=5, check=False,
        )
    require(result.returncode == 0)
    certificates = re.findall(rb'-----BEGIN CERTIFICATE-----[a-zA-Z0-9+/=\r\n]+-----END CERTIFICATE-----', result.stdout)
    keys = re.findall(rb'-----BEGIN PRIVATE KEY-----[a-zA-Z0-9+/=\r\n]+-----END PRIVATE KEY-----', result.stdout)
    require(certificates and len(keys) == 1)
    return b'\n'.join(certificates).decode('ascii') + '\n', keys[0].decode('ascii') + '\n'


def convert(wire):
    """仅接收统一运维身份。已有专用现场资料由宿主机优先保留。"""
    require(isinstance(wire, dict) and set(wire) == {'version', 'tls', 'operator', 'administrator'})
    require(type(wire['version']) is int and wire['version'] == 2)
    protocol.validate_accounts_config(wire)
    tls = wire['tls']
    require(isinstance(tls, dict) and set(tls) == {'server_name', 'identity_pkcs12', 'unlock', 'trust_der'})
    require(tls['server_name'] == 'NARI' and isinstance(tls['trust_der'], list) and len(tls['trust_der']) == 1)
    trust = _decode(tls['trust_der'][0])
    ca = ssl.DER_cert_to_PEM_cert(trust)
    certificate, key = _client_identity(tls['identity_pkcs12'], tls['unlock'])
    config = {**wire, 'tls': {'server_name': tls['server_name'], 'ca_pem': ca,
                              'server_certificate_sha256': hashlib.sha256(trust).hexdigest(),
                              'client_certificate_pem': certificate, 'client_private_key_pem': key}}
    protocol.tls_context(config)
    return json.dumps(config, separators=(',', ':')).encode('ascii')
