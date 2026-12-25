"""用隔离的内核表验证纵密维护避让，不连接任何设备。"""

from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from vertical_backup import activity


LOCAL = '0221160B:9C40'
REMOTE = '2C21160B:22B8'
MAPPED = '0000000000000000FFFF0000'


def tcp(local=LOCAL, remote=REMOTE, state='01'):
    return f'  1: {local} {remote} {state} 00000000:00000000\n'


def tracked(source='11.22.33.2', port=40000, target='11.22.33.44', service=8888, state='ESTABLISHED'):
    # 现场转发的应答目的可与采集器本地地址相同，必须按请求方向区分。
    return (f'tcp 6 431998 {state} src={source} dst={target} sport={port} dport={service} '
            f'src={target} dst=11.22.33.2 sport={service} dport=40000 [ASSURED] use=1\n')


class ActivityTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.net = self.root / 'proc/net'
        self.net.mkdir(parents=True)
        (self.net / 'tcp').write_text('  sl  local_address rem_address st\n', encoding='ascii')
        self.own = mock.Mock()
        self.own.getsockname.return_value = ('11.22.33.2', 40000)

    def test_local_tables_exclude_only_the_exact_collector_endpoint(self):
        (self.net / 'tcp').write_text(tcp(), encoding='ascii')
        (self.net / 'tcp6').write_text(tcp(MAPPED + LOCAL, MAPPED + REMOTE).lower(), encoding='ascii')
        self.assertTrue(activity.maintenance_active(self.root))
        self.assertFalse(activity.maintenance_active(self.root, self.own))
        self.own.getsockname.return_value = ('::ffff:11.22.33.2', 40000, 0, 0)
        self.assertFalse(activity.maintenance_active(self.root, self.own))
        for local in ('0221160B:9C41', '0321160B:9C40'):
            with self.subTest(local=local):
                (self.net / 'tcp6').write_text(tcp(MAPPED + local, MAPPED + REMOTE, '02'), encoding='ascii')
                self.assertTrue(activity.maintenance_active(self.root, self.own))

    def test_local_only_counts_live_management_connections(self):
        for state in ('01', '02', '03'):
            self.assertTrue(activity.has_session('sl\n' + tcp(state=state)))
        other = tcp(remote='2D21160B:22B8') + tcp(remote='2C21160B:22B9')
        closed = ''.join(tcp(state=code) for code in ('04', '05', '06', '07', '08', '09', '0A', '0B'))
        (self.net / 'tcp').write_text(other + closed, encoding='ascii')
        self.assertFalse(activity.maintenance_active(self.root))

    def test_forwarded_connections_use_original_tuple_and_support_legacy_table(self):
        for name, prefix in (('nf_conntrack', 'ipv4 2 '), ('ip_conntrack', '')):
            table = self.net / name
            with self.subTest(table=name):
                table.write_text(prefix + tracked(), encoding='ascii')
                self.assertFalse(activity.maintenance_active(self.root, self.own))
                for state in ('SYN_SENT', 'SYN_RECV', 'ESTABLISHED'):
                    table.write_text(prefix + tracked() + prefix + tracked('11.22.33.8', state=state), encoding='ascii')
                    self.assertTrue(activity.maintenance_active(self.root, self.own))
                table.write_text(prefix + tracked(port=40001), encoding='ascii')
                self.assertTrue(activity.maintenance_active(self.root, self.own))
            table.unlink()

    def test_conntrack_does_not_match_reply_only_or_closed_or_unrelated_traffic(self):
        lines = [tracked(state=state) for state in ('TIME_WAIT', 'FIN_WAIT', 'CLOSE_WAIT', 'LAST_ACK', 'CLOSE')]
        lines.extend([tracked(target='11.22.33.45'), tracked(service=8887), tracked().replace('tcp 6', 'udp 17'),
                      'tcp 6 100 ESTABLISHED src=11.22.33.44 dst=11.22.33.2 sport=8888 dport=40000 '
                      'src=11.22.33.2 dst=11.22.33.44 sport=40000 dport=8888\n'])
        (self.net / 'nf_conntrack').write_text(''.join('ipv4 2 ' + line for line in lines), encoding='ascii')
        self.assertFalse(activity.maintenance_active(self.root))

    def test_mapped_conntrack_uses_same_endpoint_as_ipv4(self):
        table = self.net / 'nf_conntrack'
        row = 'ipv6 10 ' + tracked('::ffff:11.22.33.2', target='::ffff:b16:212c')
        table.write_text(row, encoding='ascii')
        self.assertTrue(activity.maintenance_active(self.root))
        self.assertFalse(activity.maintenance_active(self.root, self.own))

    def test_read_failures_and_unknown_local_endpoint_yield_without_logging_details(self):
        self.assertFalse(activity.maintenance_active(self.root))
        self.own.getsockname.side_effect = OSError('不应输出的端点详情')
        with self.assertLogs(activity.LOG, level='WARNING') as logs:
            self.assertTrue(activity.maintenance_active(self.root, self.own))
            (self.net / 'nf_conntrack').mkdir()
            self.assertTrue(activity.maintenance_active(self.root))
            (self.net / 'nf_conntrack').rmdir()
            (self.net / 'tcp6').write_text('截断记录', encoding='utf-8')
            self.assertTrue(activity.maintenance_active(self.root))
            (self.net / 'tcp6').unlink()
            (self.net / 'tcp').unlink()
            self.assertTrue(activity.maintenance_active(self.root))
        self.assertNotIn('端点详情', ''.join(logs.output))

    def test_large_or_slow_tables_yield_without_using_partial_results(self):
        (self.net / 'tcp').write_text(tcp(state='06') * 10, encoding='ascii')
        for limit in ('MAX_BYTES', 'MAX_LINE'):
            with self.subTest(limit=limit), mock.patch.object(activity, limit, 80), self.assertLogs(activity.LOG):
                if limit == 'MAX_LINE':
                    (self.net / 'tcp').write_text(' ' * 90 + tcp(state='06'), encoding='ascii')
                self.assertTrue(activity.maintenance_active(self.root))
        with mock.patch.object(activity, 'monotonic', side_effect=(0.0, 1.0)), self.assertLogs(activity.LOG):
            self.assertTrue(activity.maintenance_active(self.root))
