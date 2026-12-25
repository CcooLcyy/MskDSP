"""采集服务安装及失败回退，授权与业务脚本不参与替换。"""

from __future__ import annotations

import logging
import os
import subprocess
import sys

from .host import atomic_write, sync_directory


NAME = 'mskdsp-vertical-backup'
PROGRAM = f'/usr/local/libexec/{NAME}.pyz'
SERVICE = f"""[Unit]
Description=MskDSP 纵密只读配置采集
After=network.target
RequiresMountsFor=/data/mskdsp/conf

[Service]
Type=oneshot
ExecStart=/usr/bin/python3 -I {PROGRAM} collect
TimeoutStartSec=95s
UMask=0077
LimitCORE=0
NoNewPrivileges=yes
PrivateTmp=yes
PrivateDevices=yes
ProtectHome=yes
ProtectSystem=strict
ReadWritePaths=/data/mskdsp/conf /var/lib/mskdsp-vertical-backup
ProtectKernelTunables=yes
ProtectControlGroups=yes
RestrictAddressFamilies=AF_INET AF_UNIX
RestrictSUIDSGID=yes
"""
TIMER = """[Unit]
Description=MskDSP 纵密配置定期采集

[Timer]
OnActiveSec=10s
OnUnitInactiveSec=5min
AccuracySec=1s

[Install]
WantedBy=timers.target
"""


def systemctl(*args):
    subprocess.run(['/usr/bin/systemctl', *args], stdin=subprocess.DEVNULL, check=True,
                   timeout=105 if args[0] == 'start' else 30)


def request_collection():
    # 只投递一次启动请求，不等待采集完成。部署管道和已验证的安装文件不能传给子进程。
    try:
        subprocess.run(['/usr/bin/systemctl', '--no-block', 'start', NAME + '.service'],
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       env={'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'}, close_fds=True, timeout=2, check=True)
    except Exception:
        # 即使调度接口异常也不能将已经保存的资料误报为投递失败或引发二次投递。
        logging.warning('采集资料已保存，首次采集调度尚未确认，保留后续定时采集')
    else:
        logging.info('已请求首次纵密只读采集，实际结果请查看采集状态')


def preflight(host):
    if (sys.version_info < (3, 9) or not (host.root / 'run/systemd/system').is_dir()
            or not all(os.access(host.root / 'usr/bin' / name, os.X_OK) for name in ('systemctl', 'python3'))):
        raise RuntimeError('缺少 Python 3.9 或 systemd')
    host.directory(host.root / 'etc/systemd/system')
    for directory in (host.auth_dir, host.state, host.conf, (host.root / PROGRAM[1:]).parent):
        try:
            host.directory(directory, private=directory in (host.auth_dir, host.state))
        except FileNotFoundError:
            # 新装路径尚未创建，已有祖先目录仍须全部通过校验。
            continue
    logging.info('纵密采集宿主机环境和路径检查通过')


def deploy(host, payload, run=systemctl):
    host.prepare()
    host.directory(host.conf)
    directory = host.directory(host.root / 'etc/systemd/system')
    program = host.root / PROGRAM[1:]
    host.directory(program.parent, create=True)
    timer = directory / (NAME + '.timer')
    replacements = {program: payload, directory / (NAME + '.service'): SERVICE.encode(), timer: TIMER.encode()}
    with host.lock(wait=True):
        previous = {}
        for path in replacements:
            try:
                previous[path] = host.read(path, 1024 * 1024)
            except FileNotFoundError:
                previous[path] = None
        try:
            for path, contents in replacements.items():
                atomic_write(path, contents, 0o644)
            run('daemon-reload')
            run('enable', '--now', timer.name)
        except Exception:
            logging.error('部署纵密采集服务失败，正在恢复原有程序和服务定义')
            if previous[timer] is None:
                try:
                    run('disable', '--now', timer.name)
                except Exception:
                    logging.warning('撤销采集定时器失败，请检查服务状态')
            for path, contents in previous.items():
                if contents is None:
                    path.unlink(missing_ok=True)
                    sync_directory(path.parent)
                else:
                    atomic_write(path, contents, 0o644)
            run('daemon-reload')
            raise
    logging.info('纵密只读采集服务已部署，保留本机独立授权')
