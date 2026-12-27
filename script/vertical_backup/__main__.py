"""仅由宿主机管理员和 systemd 调用的固定命令。"""

import json
import logging
import os
from pathlib import Path
import resource
import stat
import sys

from vertical_backup import host, install, service, verified


def show_status(system):
    status = service.status(system)
    print(json.dumps(status, separators=(',', ':')))
    if not status['fresh']:
        logging.warning('纵密采集状态已过期，请检查定时器和宿主机时间')
    elif status['device_state'] != 'ready':
        logging.warning({
            'unconfigured': '本机纵密采集资料尚未就绪，六个业务地址独立采集',
            'unauthorized': host.BLOCK_REASONS[system.block_reason()],
            'unavailable': '无法读取装置，请检查维护通路和目标端口',
            'busy': '检测到维护、暂停标记或升级任务，已避让本轮装置读取',
            'error': '装置回包、内容或一致性校验失败，请核对本机采集日志',
        }[status['device_state']])
    if status['address_state'] != 'ready':
        logging.warning('专网地址尚未采集，请确认已安装正式纵密业务脚本和配套服务')


def refresh(system):
    try:
        install.systemctl('start', install.NAME + '.service')
        show_status(system)
    except Exception:
        logging.error('授权变更已经保存，本轮采集结果暂未确认，请稍后检查状态')
        sys.exit(3)


def main():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    if os.geteuid() != 0 or len(sys.argv) != 2:
        raise PermissionError('请由管理员执行固定命令')
    system = host.Host()
    command = sys.argv[1]
    if command == 'preflight':
        install.preflight(system)
    elif command == 'install':
        install.deploy(system, Path(sys.argv[0]).read_bytes())
    elif command == 'collect':
        service.collect_once(system)
    elif command == 'resume-managed':
        if system.resume_managed():
            logging.info('已解除本机自动采集的认证暂停，下一轮定时采集时生效')
        else:
            logging.info('未发现需要解除的认证暂停，未更改本机资料')
    elif command == 'provision-status':
        print(system.provision_status())
    elif command in ('sync-verified', 'sync-direct'):
        if not stat.S_ISFIFO(os.fstat(sys.stdin.fileno()).st_mode):
            print('stale')
            return
        print(verified.receive(system, sys.stdin.buffer, direct_mode=command == 'sync-direct'), flush=True)
    elif command == 'provision':
        if not stat.S_ISFIFO(os.fstat(sys.stdin.fileno()).st_mode):
            raise PermissionError('自动准备仅接受部署管道')
        state = system.provision_status()
        if state != 'needed':
            print(state)
            return
        # 只有 sudo 成功，且目标确认缺少资料后，才请求部署端传入正文。
        print('MSKDSP_COLLECTOR_READY_V1', flush=True)
        result = system.provision(sys.stdin.buffer.read(host.MAX_AUTH + 1))
        # 资料已落盘且采集锁已释放。仅首次补缺时通知，重复部署和暂停都不能触发认证。
        if result == 'prepared':
            install.request_collection()
        print(result)
    elif command == 'authorize':
        source = os.fstat(sys.stdin.fileno())
        if sys.stdin.isatty():
            raw = system.interactive_authorization()
        elif ((stat.S_ISFIFO(source.st_mode) or stat.S_ISREG(source.st_mode))
                and source.st_uid == 0 and not source.st_mode & 0o077 and source.st_nlink == 1):
            raw = sys.stdin.buffer.read(host.MAX_AUTH + 1)
        else:
            raise ValueError('请使用受保护的标准输入')
        system.authorize(raw)
        logging.info('已更新本机采集授权，正在核对装置认证结果')
        refresh(system)
    elif command == 'revoke':
        system.revoke()
        logging.info('已撤销本机采集授权，正在刷新采集状态')
        refresh(system)
    elif command == 'status':
        show_status(system)
    else:
        raise ValueError('未知命令')


if __name__ == '__main__':
    logging.basicConfig(level=logging.INFO, format='%(message)s')
    try:
        main()
    except BlockingIOError:
        logging.error('采集或授权正在执行，未重复操作')
        sys.exit(2)
    except Exception:
        # 禁止把 TLS 解析异常、授权输入和装置回包带入终端或日志。
        logging.error('纵密只读采集命令失败，请核对命令、文件权限、授权格式和宿主服务状态')
        sys.exit(1)
