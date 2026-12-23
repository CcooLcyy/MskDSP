"""独立更新任务隔离测试：所有文件和 Docker/systemd 替身均位于临时目录。"""
import hashlib
import io
from contextlib import closing
import importlib.util
import json
import os
import sqlite3
import gzip
import stat
from pathlib import Path
from types import SimpleNamespace
import tempfile
import tarfile
import sys
import unittest
from unittest.mock import MagicMock, call, patch
import uuid

SPEC = importlib.util.spec_from_file_location("lower_update_task", Path(__file__).with_name("lower_update_task.py"))
task = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(task)


class FakeBackend:
    def __init__(self):
        self.started = []
        self.active = False
        self.fail_start = False
        self.fail_install = False
        self.fail_health = False
        self.fail_restore = False
        self.restored = False
        self.install_log = None
        self.restore_log = None
        self.previous_deleted = []
        self.image = "sha256:" + "a" * 64

    def schedule(self, operation, helper):
        self.started.append(operation)
        if self.fail_start:
            raise RuntimeError("模拟 systemd 受理失败")
        self.active = True

    def scheduled(self, operation):
        return self.active and operation in self.started

    def preflight(self, package, expected):
        return {"Image": self.image, "modules": ["DataCenter"]}

    def pin_image(self, image, tag):
        pass

    def install(self, package, log):
        self.install_log = log
        self.image = "sha256:" + "b" * 64
        if self.fail_install:
            raise RuntimeError("模拟安装失败")

    def health(self, image, modules):
        if self.fail_health and not self.restored:
            raise RuntimeError("模拟本地健康失败")
        return self.image

    def stop_container(self, log):
        log("模拟候选容器已退出")

    def restore(self, snapshot, log):
        self.restore_log = log
        self.restored = True
        if self.fail_restore:
            raise RuntimeError("模拟恢复失败")
        self.image = snapshot["Image"]

    def remove_pin(self, tag):
        self.previous_deleted.append(tag)


class UpdateTaskTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.host = self.root / "host"
        for name in ("module", "conf", "log"):
            (self.host / name).mkdir(parents=True)
            (self.host / name / "original").write_text(name)
        self.package = self.root / "upload"
        self.package.write_bytes("隔离安装包".encode())
        self.sha = hashlib.sha256(self.package.read_bytes()).hexdigest()
        self.backend = FakeBackend()
        self.manager = task.TaskManager(self.root / "tasks", self.host, self.backend, secure=False)
        self.op = str(uuid.uuid4())
        self.expected = "sha256:" + "b" * 64

    def submit(self, operation=None, sha=None):
        return self.manager.submit(operation or self.op, self.package, sha or self.sha, self.expected)

    # 相同任务重复提交必须返回原记录，不重复启动独立任务。
    def test_idempotent_submit(self):
        first = self.submit()
        self.assertEqual(first["phase"], "accepted")
        self.assertEqual(self.submit()["operation_id"], self.op)
        self.assertEqual(self.backend.started, [self.op])

    # 相同编号不同摘要必须拒绝，不可替换已经受理的包。
    def test_conflicting_content_rejected(self):
        self.submit()
        with self.assertRaisesRegex(ValueError, "内容"):
            self.submit(sha="f" * 64)

    # 上传校验失败必须在受理和调度前退出。
    def test_bad_digest(self):
        with self.assertRaisesRegex(ValueError, "摘要"):
            self.submit(sha="f" * 64)
        self.assertFalse(self.backend.started)

    # 新日志无法打开时不受理任务，日志路径恢复后可用原编号重试。
    def test_log_open_failure_does_not_admit_task(self):
        with patch.object(task, "append_task_log", side_effect=PermissionError("模拟日志路径不可写")):
            with self.assertRaisesRegex(PermissionError, "日志路径"):
                self.submit()
        self.assertFalse((self.manager.root / self.op / "state.json").exists())
        self.assertFalse(self.backend.started)
        self.assertEqual(self.submit()["phase"], "accepted")

    # 已写 accepted 但调度失败的重试必须重新调度同一个编号。
    def test_accepted_reconciles_schedule_failure(self):
        self.backend.fail_start = True
        with self.assertRaises(RuntimeError):
            self.submit()
        self.backend.fail_start = False
        result = self.submit()
        self.assertEqual(result["phase"], "accepted")
        self.assertEqual(self.backend.started, [self.op, self.op])

    # 全局互斥覆盖已经受理但尚未运行的窗口。
    def test_second_operation_rejected(self):
        self.submit()
        with self.assertRaisesRegex(ValueError, "任务"):
            self.submit(str(uuid.uuid4()))

    # 新版本成功后保留旧镜像和模块/配置，日志独立保留。
    def test_success_preserves_one_previous(self):
        self.submit()
        result = self.manager.run(self.op)
        self.assertEqual(result["phase"], "succeeded")
        previous = json.loads((self.root / "tasks" / "previous.json").read_text())
        self.assertEqual(previous["operation_id"], self.op)
        self.assertTrue((self.root / "tasks" / self.op / "backup" / "conf" / "original").exists())
        self.assertEqual((self.host / "log" / "original").read_text(), "log")
        self.assertIn("默认容器部署校验通过", result["log_tail"])
        log = self.host / "log" / "update" / self.op / "task.log"
        self.assertEqual(self.backend.install_log, log)
        self.assertIn("任务已持久受理", log.read_text(encoding="utf-8"))
        self.assertFalse((self.root / "tasks" / self.op / "task.log").exists())

    # 仅新版本可跳过已声明退役的 ConfigPusher，其他模块及回退后的旧版本仍按原清单检查。
    def test_candidate_health_only_skips_retired_config_pusher(self):
        original = ["ConfigPusher", "ConfigPusherExtra", "DataCenter"]
        for retired, missing, phase in (
            (False, {"ConfigPusher"}, "rolled_back"),
            (True, {"ConfigPusher", "DataCenter"}, "rolled_back"),
            (True, {"ConfigPusher"}, "succeeded"),
        ):
            with self.subTest(retired=retired, missing=missing):
                operation = str(uuid.uuid4())
                self.submit(operation)
                snapshot = self.backend.preflight(self.package, self.expected)
                snapshot.update(modules=original.copy(), update_config_pusher_retired=retired)

                def health(image, modules):
                    if image == self.expected and missing.intersection(modules):
                        raise RuntimeError("候选容器缺少应就绪的模块")
                    return image

                with patch.object(self.backend, "preflight", return_value=snapshot), \
                        patch.object(self.backend, "health", side_effect=health) as check:
                    result = self.manager.run(operation)
                self.assertEqual(result["phase"], phase)
                self.assertEqual(snapshot["modules"], original)
                checks = [call(self.expected, original[1:] if retired else original)]
                if phase == "rolled_back":
                    checks.append(call(snapshot["Image"], original))
                self.assertEqual(check.call_args_list, checks)
                self.assertEqual("ConfigPusher.sock" in result["log_tail"], retired)

    # 健康失败必须自动恢复模块、配置和旧镜像，不能报告升级成功。
    def test_health_failure_restores(self):
        self.submit()
        self.backend.fail_health = True
        candidate_config = self.host / "conf" / "candidate"

        def install_candidate(package, log):
            candidate_config.write_text("新配置", encoding="utf-8")

        def confirm_stop(log):
            self.assertEqual(candidate_config.read_text(encoding="utf-8"), "新配置")
            log("模拟候选容器已退出")

        with patch.object(self.backend, "install", side_effect=install_candidate), \
                patch.object(self.backend, "stop_container", side_effect=confirm_stop) as stop:
            result = self.manager.run(self.op)
        stop.assert_called_once()
        self.assertEqual(result["phase"], "rolled_back")
        self.assertFalse(candidate_config.exists())
        self.assertTrue(self.backend.restored)
        self.assertEqual(result["actual_image_id"], "sha256:" + "a" * 64)
        self.assertFalse((self.root / "tasks" / self.op / "backup").exists())
        self.assertFalse((self.root / "tasks" / self.op / "package").exists())
        log = self.host / "log" / "update" / self.op / "task.log"
        self.assertEqual(self.backend.restore_log, log)
        self.assertIn("已自动恢复原镜像", log.read_text(encoding="utf-8"))

    # 不能确认候选容器退出时保留现场文件和恢复材料。
    def test_rollback_does_not_write_if_container_stop_unconfirmed(self):
        self.submit()
        self.backend.fail_health = True
        candidate_config = self.host / "conf" / "original"

        def install_candidate(package, log):
            candidate_config.write_text("新配置", encoding="utf-8")

        with patch.object(self.backend, "install", side_effect=install_candidate), \
                patch.object(self.backend, "stop_container", side_effect=RuntimeError("无法确认容器退出")):
            result = self.manager.run(self.op)
        self.assertEqual(result["phase"], "rollback_failed")
        self.assertFalse(self.backend.restored)
        self.assertEqual(candidate_config.read_text(encoding="utf-8"), "新配置")
        self.assertEqual((self.manager.root / self.op / "backup" / "conf" / "original").read_text(), "conf")

    # 仅带能力标记的新包可以用专用退出码保留仍在运行的旧容器。
    def test_preparation_failure_preserves_running_container_only_for_supported_package(self):
        for supports_code in (False, True):
            with self.subTest(supports_code=supports_code):
                operation = str(uuid.uuid4())
                self.submit(operation)
                snapshot = self.backend.preflight(self.package, self.expected)
                snapshot["update_preparation_failure_exit"] = supports_code
                with patch.object(self.backend, "preflight", return_value=snapshot), \
                        patch.object(self.backend, "install", side_effect=task.InstallationPreparationFailure("暂存失败")), \
                        patch.object(self.backend, "stop_container", wraps=self.backend.stop_container) as stop:
                    result = self.manager.run(operation)
                self.assertEqual(result["phase"], "failed" if supports_code else "rolled_back")
                self.assertEqual(stop.call_count, 0 if supports_code else 1)
                self.assertFalse((self.manager.root / operation / "backup").exists())
                self.assertIn("mskdsp-rollback:" + operation, self.backend.previous_deleted)

    # 受理后阶段日志写入失败仍要完成健康检查失败后的回退。
    def test_log_write_failure_does_not_prevent_rollback(self):
        self.submit()
        self.backend.fail_health = True
        with patch.object(task, "append_task_log", side_effect=OSError("模拟日志磁盘写失败")), patch.object(sys, "stderr", io.StringIO()) as stderr:
            result = self.manager.run(self.op)
        self.assertEqual(result["phase"], "rolled_back")
        self.assertTrue(self.backend.restored)
        self.assertIn("模拟日志磁盘写失败", stderr.getvalue())

    # 安装命令失败也必须自动恢复；恢复失败需要明确终态并保留材料。
    def test_rollback_failure_preserves_backup(self):
        self.submit()
        self.backend.fail_install = True
        self.backend.fail_restore = True
        result = self.manager.run(self.op)
        self.assertEqual(result["phase"], "rollback_failed")
        self.assertTrue((self.root / "tasks" / self.op / "backup").exists())
        with self.assertRaisesRegex(ValueError, "任务"):
            self.submit(str(uuid.uuid4()))

    # 两次成功更新只保留最近一次恢复材料，成功前不删除旧材料。
    def test_rotation_after_success_only(self):
        self.submit()
        self.manager.run(self.op)
        old_backup = self.root / "tasks" / self.op / "backup"
        second = str(uuid.uuid4())
        self.submit(second)
        self.assertTrue(old_backup.exists())
        self.manager.run(second)
        self.assertFalse(old_backup.exists())
        self.assertTrue((self.root / "tasks" / second / "backup").exists())

    # 符号链接上传文件不能成为 root 执行来源。
    @unittest.skipUnless(hasattr(Path, "symlink_to"), "系统不支持符号链接")
    def test_upload_symlink_rejected(self):
        link = self.root / "link"
        try:
            link.symlink_to(self.package)
        except OSError:
            self.skipTest("当前账户不能创建符号链接")
        with self.assertRaises((ValueError, OSError)):
            self.manager.submit(self.op, link, self.sha, self.expected)

    # task UUID 不允许目录穿越。
    def test_invalid_operation(self):
        with self.assertRaises(ValueError):
            self.submit("../escape")

    # accepted 的查询能调和调度回执丢失，仍使用原编号和 root helper。
    def test_query_reconciles_accepted(self):
        self.submit()
        self.backend.active = False
        self.manager.reconcile(self.op)
        self.assertEqual(self.backend.started, [self.op, self.op])

    # 安装过程被外部中断不能重新安装，需明确恢复材料仍保留。
    def test_interrupted_install_is_not_reinstalled(self):
        self.submit()
        state = self.manager.state(self.op)
        self.manager.save(state, "installing", "模拟已开始安装")
        self.backend.active = False
        self.assertEqual(self.manager.reconcile(self.op)["phase"], "rollback_failed")
        self.assertEqual(self.backend.started, [self.op])

    # 标准 module 中的相对 so 链接需保留，越界链接必须拒绝。
    def test_module_relative_link_preserved(self):
        library = self.host / "module" / "libX.so.1"
        library.write_text("模块")
        link = self.host / "module" / "libX.so"
        try:
            link.symlink_to(library.name)
        except OSError:
            self.skipTest("当前账户不能创建符号链接")
        self.submit()
        self.assertEqual(self.manager.run(self.op)["phase"], "succeeded")
        copied = self.root / "tasks" / self.op / "backup" / "module" / "libX.so"
        self.assertTrue(copied.is_symlink())
        self.assertEqual(copied.read_text(), "模块")

    # module 内链接不能越界读取配置或系统文件。
    def test_module_escaping_link_rejected(self):
        try:
            (self.host / "module" / "escape").symlink_to("../conf/original")
        except OSError:
            self.skipTest("当前账户不能创建符号链接")
        self.submit()
        self.assertEqual(self.manager.run(self.op)["phase"], "failed")

    # 成功提交之后清理历史目录失败只能记录警告，不能触发回退。
    def test_success_cleanup_failure_is_warning(self):
        self.submit()
        with patch.object(self.manager, "cleanup_terminal", side_effect=OSError("模拟清理失败")):
            result = self.manager.run(self.op)
        self.assertEqual(result["phase"], "succeeded")
        self.assertFalse(self.backend.restored)
        self.assertIn("清理失败", result["log_tail"])

    # 已恢复业务后清理失败不得误报恢复失败。
    def test_rollback_cleanup_failure_is_warning(self):
        self.submit()
        self.backend.fail_health = True
        with patch.object(self.manager, "cleanup_terminal", side_effect=OSError("模拟清理失败")):
            result = self.manager.run(self.op)
        self.assertEqual(result["phase"], "rolled_back")
        self.assertTrue(self.backend.restored)

    # 活跃 WAL 数据库必须在线备份，快照包含已提交事务且不混入旧 WAL/SHM。
    def test_sqlite_wal_snapshot_is_consistent(self):
        database = self.host / "conf" / "config.db"
        with closing(sqlite3.connect(database)) as connection:
            connection.execute("PRAGMA journal_mode=WAL")
            connection.execute("CREATE TABLE settings(value TEXT)")
            connection.execute("INSERT INTO settings VALUES ('已提交')")
            connection.commit()
            self.submit()
            self.assertEqual(self.manager.run(self.op)["phase"], "succeeded")
            backup = self.root / "tasks" / self.op / "backup" / "conf"
            self.assertFalse((backup / "config.db-wal").exists())
            self.assertFalse((backup / "config.db-shm").exists())
            with closing(sqlite3.connect(backup / "config.db")) as copied:
                self.assertEqual(copied.execute("SELECT value FROM settings").fetchone()[0], "已提交")

    # SQLite 一致快照失败时必须在替换业务之前终止。
    def test_sqlite_snapshot_failure_is_preflight_failure(self):
        with closing(sqlite3.connect(self.host / "conf" / "config.db")) as connection:
            connection.execute("CREATE TABLE test(value TEXT)")
        self.submit()
        with patch.object(task, "copy_database", side_effect=TimeoutError("快照超时")):
            result = self.manager.run(self.op)
        self.assertEqual(result["phase"], "failed")
        self.assertFalse(self.backend.restored)
        self.assertEqual(self.backend.image, "sha256:" + "a" * 64)

    # 回退候选若正好是原先前版本，清理必须保护 previous 引用的镜像。
    def test_rollback_cleanup_protects_previous_image(self):
        self.submit()
        self.backend.fail_health = True
        self.manager.run(self.op)
        previous_image = "sha256:" + "c" * 64
        task.atomic_json(self.root / "tasks" / "previous.json", {"operation_id": str(uuid.uuid4()), "image_id": previous_image})
        backend = task.Backend()
        self.manager.backend = backend
        data = self.manager.state(self.op)
        snapshot = {"Image": "sha256:" + "a" * 64, "update_candidate_tag": "mskdsp:previous"}
        with patch.object(backend, "remove_pin"), patch.object(backend, "command", return_value=json.dumps([{"Id": previous_image}])), patch.object(backend, "cleanup_image") as cleanup:
            self.manager.cleanup_terminal(data, snapshot, None)
        self.assertIn(previous_image, cleanup.call_args.args[1])

    # 文件锁实际互斥，不能只靠进程内布尔状态保护安装。
    def test_execution_lock_is_exclusive(self):
        with task.exclusive(self.root / "tasks" / "real.lock"):
            with self.assertRaises(OSError):
                with task.exclusive(self.root / "tasks" / "real.lock"):
                    self.fail("同一设备锁不得被第二个执行者获得")


class BackendContractTest(unittest.TestCase):
    # 已退出的旧容器可在 SIGKILL 后普通删除；运行、未知和查询失败均终止回退。
    def test_stop_container_requires_confirmed_exit(self):
        container_id = "a" * 64
        for found, state, removed in (
            ("", None, False),
            (container_id, {"Status": "exited", "Running": False, "Pid": 0, "ExitCode": 137}, True),
            (container_id, {"Status": "running", "Running": True, "Pid": 123, "ExitCode": 0}, False),
            (container_id, {"Status": "unknown", "Running": False, "Pid": 0, "ExitCode": 0}, False),
            (container_id, RuntimeError("查询失败"), False),
        ):
            with self.subTest(found=bool(found), state=state):
                backend = task.Backend()
                log = MagicMock()
                results = [found, "", state if isinstance(state, Exception) else json.dumps(state), ""]
                with patch.object(backend, "command", side_effect=results) as command:
                    if found and not removed:
                        with self.assertRaises(RuntimeError):
                            backend.stop_container(log)
                    else:
                        backend.stop_container(log)
                calls = [call.args for call in command.call_args_list]
                if found:
                    self.assertEqual(calls[1], ("docker", "stop", "--time", "25", container_id))
                    self.assertEqual(calls[2][:2], ("docker", "inspect"))
                else:
                    self.assertEqual(len(calls), 1)
                self.assertEqual(calls[3:], [("docker", "rm", container_id)] if removed else [])
                if removed:
                    self.assertIn("137", str(log.call_args_list))

    # 唯一允许的新默认 DNS 是共享 host resolved，且必须配合系统总线挂载。
    def test_host_resolved_dns_requires_system_bus(self):
        backend = task.Backend()
        for bus, dns, accepted in ((False, [], True), (True, ["127.0.0.53"], True),
                                   (False, ["127.0.0.53"], False), (True, ["8.8.8.8"], False),
                                   (True, ["127.0.0.53", "8.8.8.8"], False)):
            with self.subTest(bus=bus, dns=dns):
                snapshot = self.default_snapshot()
                snapshot["HostConfig"]["Dns"] = dns
                if bus:
                    snapshot["HostConfig"]["Binds"].append("/run/dbus/system_bus_socket:/run/dbus/system_bus_socket:ro")
                with patch.object(backend, "command", return_value=json.dumps([{"Config": {"Env": []}}])):
                    if accepted:
                        backend.validate_deployment(snapshot)
                    else:
                        with self.assertRaisesRegex(ValueError, "Dns"):
                            backend.validate_deployment(snapshot)

    # 回退新部署恢复 resolved DNS，回退旧部署不增加 DNS 参数。
    def test_restore_preserves_host_resolved_dns(self):
        backend = task.Backend()
        for configured in (False, True):
            with self.subTest(configured=configured):
                snapshot = self.default_snapshot()
                if configured:
                    snapshot["HostConfig"]["Binds"].append("/run/dbus/system_bus_socket:/run/dbus/system_bus_socket:ro")
                    snapshot["HostConfig"]["Dns"] = ["127.0.0.53"]
                with patch.object(backend, "command") as command:
                    backend.restore(snapshot, Path("unused"))
                args = command.call_args.args
                self.assertEqual("--dns" in args, configured)
                if configured:
                    self.assertEqual(args[args.index("--dns") + 1], "127.0.0.53")

    # 新旧默认部署均可更新，只放行单个只读系统总线挂载，拒绝可写和扩展目录。
    def test_optional_readonly_system_bus_mount_is_default(self):
        backend = task.Backend()
        bus = "/run/dbus/system_bus_socket:/run/dbus/system_bus_socket:ro"
        for binding in (None, bus, bus.removesuffix(":ro"), "/run/dbus:/run/dbus:ro", bus + ",z"):
            with self.subTest(binding=binding):
                snapshot = self.default_snapshot()
                if binding:
                    snapshot["HostConfig"]["Binds"].append(binding)
                with patch.object(backend, "command", return_value=json.dumps([{"Config": {"Env": []}}])):
                    if binding in (None, bus):
                        backend.validate_deployment(snapshot)
                    else:
                        with self.assertRaises(ValueError):
                            backend.validate_deployment(snapshot)

    # 回退只恢复快照已有的系统总线挂载，不能给旧容器增加新的宿主机访问。
    def test_restore_preserves_optional_system_bus_only_when_present(self):
        backend = task.Backend()
        bus = "/run/dbus/system_bus_socket:/run/dbus/system_bus_socket:ro"
        for mounted in (False, True):
            with self.subTest(mounted=mounted):
                snapshot = self.default_snapshot()
                if mounted:
                    snapshot["HostConfig"]["Binds"].append(bus)
                with patch.object(backend, "command") as command:
                    backend.restore(snapshot, Path("unused"))
                self.assertEqual(bus in command.call_args.args, mounted)

    # 即使路径完全相同，也不接受重复总线挂载以免预检与回退后的参数不一致。
    def test_duplicate_system_bus_mount_is_rejected(self):
        snapshot = self.default_snapshot()
        snapshot["HostConfig"]["Binds"] += ["/run/dbus/system_bus_socket:/run/dbus/system_bus_socket:ro"] * 2
        with self.assertRaisesRegex(ValueError, "重复"):
            task.Backend().validate_deployment(snapshot)

    def default_snapshot(self):
        return {"Image": "old", "State": {"Running": True, "Pid": 123},
                "Config": {"Entrypoint": ["./MskDSP"], "Cmd": None, "WorkingDir": "/opt/mskdsp", "User": "", "Env": []},
                "HostConfig": {"Binds": ["/dev:/dev", "/data/mskdsp/conf:/opt/mskdsp/conf", "/data/mskdsp/module:/opt/mskdsp/module", "/data/mskdsp/log:/opt/mskdsp/log"],
                               "NetworkMode": "host", "Privileged": True, "RestartPolicy": {"Name": "unless-stopped"}, "LogConfig": {"Type": "none"}}}

    # systemd 独立进程不能等待 SSH、分配 PTY 或关联调用端生存期。
    def test_systemd_argv(self):
        backend = task.Backend()
        with patch.object(backend, "command") as command:
            backend.schedule("abc", Path("/var/lib/mskdsp-update/abc/helper.py"))
        args = command.call_args.args
        self.assertEqual(args[0], "systemd-run")
        self.assertIn("--collect", args)
        self.assertNotIn("--wait", args)
        self.assertNotIn("--pty", args)
        self.assertEqual(args[-3:], ("run", "--operation-id", "abc"))

    # 恢复命令必须恢复默认部署的设备、三项业务挂载、网络和重启策略。
    def test_restore_argv(self):
        backend = task.Backend()
        with patch.object(backend, "command") as command:
            backend.restore({"Image": "sha256:" + "a" * 64}, Path("unused"))
        args = command.call_args.args
        self.assertEqual(args[:3], ("docker", "run", "-d"))
        self.assertIn("/dev:/dev", args)
        self.assertIn("/data/mskdsp/module:/opt/mskdsp/module", args)
        self.assertIn("/data/mskdsp/conf:/opt/mskdsp/conf", args)
        self.assertIn("/data/mskdsp/log:/opt/mskdsp/log", args)
        self.assertIn("unless-stopped", args)
        self.assertIn("host", args)

    # 自定义命令、环境变量或挂载必须在更改部署前拒绝。
    def test_custom_deployment_rejected(self):
        backend = task.Backend()
        data = {"Config": {"Entrypoint": ["custom"]}, "HostConfig": {}}
        with self.assertRaisesRegex(ValueError, "默认部署"):
            backend.validate_deployment(data)

    # 默认安装器部署可恢复；自定义 IPC、sysctl、入口环境必须拒绝。
    def test_default_deployment_and_custom_options(self):
        backend = task.Backend()
        for key, value in [(None, None), ("Sysctls", {"net.ipv4.ip_forward": "1"}), ("IpcMode", "host"), ("Runtime", "custom")]:
            data = self.default_snapshot()
            if key:
                data["HostConfig"][key] = value
            with patch.object(backend, "command", return_value=json.dumps([{"Config": {"Env": []}}])):
                if key:
                    with self.assertRaises(ValueError):
                        backend.validate_deployment(data)
                else:
                    backend.validate_deployment(data)

    # 特权容器的默认 SELinux 标记与 host 网络默认主机名应组合通过预检。
    def test_docker_normalized_defaults_accepted(self):
        backend = task.Backend()
        container_id = "418aed6321b7" + "a" * 52
        for options in (None, [], ["label=disable"]):
            for hostname in (None, "", container_id[:12], "daniel-H410M-K"):
                with self.subTest(options=options, hostname=hostname):
                    data = self.default_snapshot()
                    data["Id"] = container_id
                    data["HostConfig"]["SecurityOpt"] = options
                    data["Config"]["Hostname"] = hostname
                    before = json.dumps(data, sort_keys=True)
                    with patch.object(task.socket, "gethostname", return_value="daniel-H410M-K"), patch.object(backend, "command", return_value=json.dumps([{"Config": {"Env": []}}])):
                        backend.validate_deployment(data)
                    self.assertEqual(json.dumps(data, sort_keys=True), before)

    # 只兼容单项默认标记，不能放行显式定制、混合列表或错误类型。
    def test_custom_security_options_rejected(self):
        backend = task.Backend()
        for options in (["seccomp=unconfined"], ["apparmor=unconfined"], ["no-new-privileges"],
                        ["label=type:custom_t"], ["label=disable", "seccomp=unconfined"],
                        ["label=disable", "label=disable"], "label=disable", "", {}):
            with self.subTest(options=options):
                data = self.default_snapshot()
                data["HostConfig"]["SecurityOpt"] = options
                with patch.object(backend, "command", return_value=json.dumps([{"Config": {"Env": []}}])):
                    with self.assertRaisesRegex(ValueError, "SecurityOpt"):
                        backend.validate_deployment(data)

    # 默认安全标记不能绕过自定义主机名或原有默认部署约束。
    def test_normalized_defaults_keep_custom_guards(self):
        backend = task.Backend()
        cases = [("Config", "Hostname", "custom-host", "自定义主机名"),
                 ("HostConfig", "Privileged", False, "默认部署"),
                 ("HostConfig", "NetworkMode", "bridge", "默认部署"),
                 ("HostConfig", "CapDrop", ["ALL"], "CapDrop"),
                 ("Config", "Env", ["CUSTOM=1"], "自定义环境变量")]
        for section, key, value, error in cases:
            with self.subTest(key=key):
                data = self.default_snapshot()
                data["HostConfig"]["SecurityOpt"] = ["label=disable"]
                data["Config"]["Hostname"] = "daniel-H410M-K"
                data[section][key] = value
                with patch.object(task.socket, "gethostname", return_value="daniel-H410M-K"), patch.object(backend, "command", return_value=json.dumps([{"Config": {"Env": []}}])):
                    with self.assertRaisesRegex(ValueError, error):
                        backend.validate_deployment(data)

    # 安装与回退均依赖默认特权和 host 网络，不应传入主机名或安全选项覆盖。
    def test_install_and_restore_keep_docker_defaults(self):
        backend = task.Backend()
        process = MagicMock()
        process.wait.return_value = 0

        def start_installer(*_args, stdout, **_kwargs):
            stdout.write(b"installer output\n")
            return process

        with tempfile.TemporaryDirectory() as temporary, patch.object(task.subprocess, "Popen", side_effect=start_installer) as popen:
            log = Path(temporary) / "task.log"
            log.write_bytes(b"accepted\n")
            backend.install(Path("package"), log)
            self.assertEqual(log.read_bytes(), b"accepted\ninstaller output\n")
            process.wait.return_value = task.PREPARATION_FAILURE_EXIT
            with self.assertRaises(task.InstallationPreparationFailure):
                backend.install(Path("package"), log)
        self.assertEqual(popen.call_args.args[0], ["/bin/bash", "package", "start"])
        self.assertEqual(popen.call_args.kwargs["env"]["MSKDSP_MANAGED_UPDATE"], "1")
        data = self.default_snapshot()
        data["HostConfig"]["SecurityOpt"] = ["label=disable"]
        data["Config"]["Hostname"] = "daniel-H410M-K"
        with patch.object(backend, "command") as command:
            backend.restore(data, Path("unused"))
        args = command.call_args.args
        self.assertIn("--privileged", args)
        self.assertEqual(args[args.index("--network") + 1], "host")
        self.assertNotIn("--security-opt", args)
        self.assertNotIn("--hostname", args)

    # 真实包解析在调用安装器前验证配置摘要、主机架构和受管理更新标记。
    def test_preflight_archive_identity_architecture_and_marker(self):
        def write_candidate(package, **settings):
            config = json.dumps({"architecture": "amd64", "os": "linux", **settings}).encode()
            expected = "sha256:" + hashlib.sha256(config).hexdigest()
            content = io.BytesIO()
            with tarfile.open(fileobj=content, mode="w") as archive:
                files = {expected[7:] + ".json": config, "manifest.json": json.dumps([{"Config": expected[7:] + ".json", "RepoTags": ["mskdsp:new"]}]).encode(),
                         "blobs/sha256/" + "c" * 64: b"x" * (2 * 1024**2)}
                for name, value in files.items():
                    member = tarfile.TarInfo(name)
                    member.size = len(value)
                    archive.addfile(member, io.BytesIO(value))
            # 安装脚本中即使出现同名声明，也不能把重打包的旧镜像视为已退役。
            package.write_bytes(b"#!/bin/bash\nMSKDSP_MANAGED_UPDATE_V1=1\nMSKDSP_CONFIG_PUSHER_RETIRED_V1=1\n__ARCHIVE_BELOW__\n" + gzip.compress(content.getvalue()))
            return expected

        with tempfile.TemporaryDirectory() as temporary:
            package = Path(temporary) / "package"
            expected = write_candidate(package)
            backend = task.Backend()
            snapshot = self.default_snapshot()
            def command(*args, **kwargs):
                if args[:2] == ("docker", "info"):
                    return temporary
                if args[:3] == ("docker", "image", "inspect"):
                    return json.dumps([{"Config": {"Env": []}}])
                return ""
            original = ["ConfigPusher", "DataCenter"]
            with patch.object(backend, "command", side_effect=command), patch.object(backend, "inspect", return_value=snapshot), \
                    patch.object(backend, "module_sockets", return_value=original.copy()), patch.object(backend, "health", return_value="old") as health, \
                    patch.object(task.shutil, "which", return_value="fake"), patch.object(task.platform, "machine", return_value="x86_64"):
                result = backend.preflight(package, expected)
                self.assertEqual(result["update_candidate_tag"], "mskdsp:new")
                self.assertFalse(result["update_preparation_failure_exit"])
                self.assertFalse(result["update_config_pusher_retired"])
                package.write_bytes(package.read_bytes().replace(b"__ARCHIVE_BELOW__\n",
                    task.PREPARATION_FAILURE_MARKER + b"\n__ARCHIVE_BELOW__\n", 1))
                self.assertTrue(backend.preflight(package, expected)["update_preparation_failure_exit"])
                with self.assertRaisesRegex(ValueError, "镜像身份"):
                    backend.preflight(package, "sha256:" + "f" * 64)
                with patch.object(task.platform, "machine", return_value="aarch64"):
                    with self.assertRaisesRegex(ValueError, "架构"):
                        backend.preflight(package, expected)
                package.write_bytes(package.read_bytes().replace(task.MANAGED_MARKER, b"OLD_PACKAGE=1"))
                with self.assertRaisesRegex(ValueError, "受管理"):
                    backend.preflight(package, expected)

                # 只接受候选镜像中的精确声明，且原机预检不受候选版本影响。
                marker = "MSKDSP_CONFIG_PUSHER_RETIRED_V1=1"
                for env, retired in (([marker + "0"], False), (marker, False),
                                     ([marker, "MSKDSP_CONFIG_PUSHER_RETIRED_V1=0"], False),
                                     (["TZ=Asia/Shanghai", marker], True)):
                    with self.subTest(env=env):
                        expected = write_candidate(package, config={"Env": env})
                        health.reset_mock()
                        result = backend.preflight(package, expected)
                        self.assertEqual(result["update_config_pusher_retired"], retired)
                        health.assert_called_once_with("old", original, timeout=5)

    # 缺失任务有稳定错误标记；CLI 只在 stdout 返回一个 JSON。
    def test_cli_json_and_missing_operation_marker(self):
        with tempfile.TemporaryDirectory() as temporary:
            manager = task.TaskManager(Path(temporary), Path(temporary), FakeBackend(), secure=False)
            operation = str(uuid.uuid4())
            with self.assertRaisesRegex(ValueError, "LOWER_UPDATE_TASK_NOT_FOUND"):
                manager.query(operation)
            data = {"operation_id": operation, "phase": "succeeded", "message": "完成"}
            with patch.object(task, "ReadOnlyTaskManager", return_value=manager), patch.object(manager, "query", return_value=data), patch.object(manager, "reconcile") as reconcile, patch.object(task.os, "geteuid", return_value=0, create=True), patch.object(task, "ensure_secure"), patch.object(sys, "argv", ["helper", "query", "--operation-id", operation]), patch.object(sys, "stdout", new_callable=io.StringIO) as stdout:
                self.assertEqual(task.main(), 0)
                self.assertEqual(json.loads(stdout.getvalue()), data)
                reconcile.assert_not_called()

    # 平台连接状态不参与健康检查；检查仅使用本地管理端口及原模块。
    def test_health_uses_local_endpoints(self):
        backend = task.Backend()
        snapshot = {"Image": "old", "State": {"Running": True, "Pid": 123}}
        with patch.object(backend, "inspect", return_value=snapshot), patch.object(task.socket, "create_connection") as connection, patch.object(backend, "connect_unix", return_value=True) as unix:
            self.assertEqual(backend.health("old", ["DataCenter"], timeout=1), "old")
        self.assertEqual(connection.call_args.args[0], ("127.0.0.1", 17000))
        self.assertEqual(str(unix.call_args.args[0]).replace("\\", "/"), "/proc/123/root/opt/mskdsp/socket/DataCenter.sock")

    # 管理端口不通，不能因为容器运行就误报成功。
    def test_missing_manager_port_fails_health(self):
        backend = task.Backend()
        snapshot = {"Image": "old", "State": {"Running": True, "Pid": 123}}
        with patch.object(backend, "inspect", return_value=snapshot), patch.object(task.socket, "create_connection", side_effect=OSError("拒绝连接")), patch.object(task.time, "monotonic", side_effect=[0, 0, 2]), patch.object(task.time, "sleep"):
            with self.assertRaisesRegex(RuntimeError, "健康检查超时"):
                backend.health("old", [], timeout=1)

    # containerd 返回 manifest ID 时，契约实际身份必须返回已核验的 config ID。
    def test_verified_manifest_returns_config_identity(self):
        backend = task.Backend()
        snapshot = {"Image": "manifest-id", "State": {"Running": True, "Pid": 123}}
        with patch.object(backend, "inspect", return_value=snapshot), patch.object(backend, "image_matches", return_value=True), patch.object(task.socket, "create_connection"):
            self.assertEqual(backend.health("config-id", [], timeout=1), "config-id")
            self.assertEqual(backend.last_runtime_image, "manifest-id")

    # manifest/config 不同时，真实流式镜像校验需读取正确配置内容摘要。
    def test_streamed_image_identity(self):
        backend = task.Backend()
        config = b'{"architecture":"amd64","os":"linux"}'
        expected = "sha256:" + hashlib.sha256(config).hexdigest()
        archive = io.BytesIO()
        with tarfile.open(fileobj=archive, mode="w") as writer:
            member = tarfile.TarInfo("blobs/sha256/" + expected[7:])
            member.size = len(config)
            writer.addfile(member, io.BytesIO(config))
        process = MagicMock()
        process.stdout = io.BytesIO(archive.getvalue())
        process.wait.return_value = 0
        process.poll.return_value = 0
        with patch.object(task.subprocess, "Popen", return_value=process) as popen, patch.object(task.threading, "Timer"):
            self.assertTrue(backend.image_matches("manifest-id", expected))
        self.assertEqual(popen.call_args.args[0], ["docker", "image", "save", "manifest-id"])

    # 安装超时必须结束整个安装进程组，再交给状态机执行恢复。
    def test_install_timeout_terminates_group(self):
        backend = task.Backend()
        process = MagicMock()
        process.pid = 123
        process.wait.side_effect = [task.subprocess.TimeoutExpired("installer", 1800), 0]
        with tempfile.TemporaryDirectory() as temporary, patch.object(task.subprocess, "Popen", return_value=process) as popen, patch.object(task.os, "killpg", create=True) as killpg:
            with self.assertRaisesRegex(RuntimeError, "进程组已终止"):
                backend.install(Path("fake-installer"), Path(temporary) / "task.log")
        self.assertTrue(popen.call_args.kwargs["start_new_session"])
        killpg.assert_called_once_with(123, task.signal.SIGTERM)


class HelperDirectoryTest(unittest.TestCase):
    """模拟系统目录与本机账号库，所有阶段都执行生产权限判定。"""

    def setUp(self):
        self.root = Path("/usr/local/libexec/mskdsp-update").absolute()
        self.script = self.root / ("lower_update_task-" + "a" * 64 + ".py")
        self.usr = Path("/usr").absolute()
        self.entries = {path: self.info(0o775) for path in self.root.parents if path != self.usr.parent}
        self.entries[self.root] = self.info(0o700)
        self.entries[self.script] = self.info(0o500, kind=stat.S_IFREG)
        self.entries[Path("/etc").absolute()] = self.info(0o775)
        for name in ("nsswitch.conf", "passwd", "group"):
            self.entries[Path("/etc", name).absolute()] = self.info(0o644, kind=stat.S_IFREG)
        self.config = "passwd: files systemd\ngroup: files\ninitgroups: files systemd\n"
        self.ordinary = ["operator"]
        self.answers = {
            "passwd": "root:x:0:0::/root:/bin/sh\noperator:x:1000:100::/home/operator:/bin/sh\n",
            "group": "root:x:0:root\nusers:x:100:operator\n",
            "initgroups": "operator    100 27\n",
        }
        self.attributes = {}
        self.stub(Path, "lstat", new=lambda path: self.lookup(path))
        self.stub(Path, "read_text", new=lambda path, **kwargs: self.config)
        self.xattrs = self.stub(os, "listxattr", create=True,
                               side_effect=lambda path, *, follow_symlinks: self.attributes.get(Path(path).absolute(), []))
        self.query = self.stub(task.subprocess, "run", side_effect=self.getent)
        self.mkdir = self.stub(Path, "mkdir", side_effect=AssertionError("只读预检不能创建目录"))
        self.stub(task.Backend, "environment_preflight", return_value=None)
        self.stub(task, "scan_business_sources", return_value=[])

    def stub(self, obj, name, **kwargs):
        mocked = patch.object(obj, name, **kwargs)
        self.addCleanup(mocked.stop)
        return mocked.start()

    @staticmethod
    def info(mode, uid=0, gid=0, kind=stat.S_IFDIR, inode=1):
        return SimpleNamespace(st_uid=uid, st_gid=gid, st_mode=kind | mode, st_dev=1, st_ino=inode,
                               st_nlink=1, st_size=100, st_mtime_ns=1, st_ctime_ns=1)

    def lookup(self, path):
        info = self.entries.get(path.absolute(), self.info(0o755))
        if info is None:
            raise FileNotFoundError()
        return info

    def getent(self, command, **options):
        self.assertEqual(command[0], "/usr/bin/getent")
        self.assertTrue(options["check"])
        self.assertGreater(options["timeout"], 0)
        if command[1] == "initgroups":
            self.assertEqual(command[2:], self.ordinary)
        return SimpleNamespace(stdout=self.answers[command[1]])

    # 现场三个系统祖先同时为 0775，每轮只查一次身份，预检与执行之间必须重查。
    def test_trusted_system_ancestors_are_checked_once_per_stage(self):
        self.assertTrue(task.preflight_environment())
        self.assertEqual(self.query.call_count, 3)
        argv = ["helper", "submit", "--operation-id", str(uuid.uuid4()), "--package-path", "/home/test/package",
                "--package-sha256", "a" * 64, "--expected-image-id", "sha256:" + "b" * 64]
        with patch.object(task, "__file__", str(self.script)), patch.object(sys, "argv", argv), \
                patch.object(os, "geteuid", return_value=0, create=True), patch.object(os, "umask"), \
                patch.dict(os.environ), patch.object(task, "TaskManager") as manager, \
                patch.object(sys, "stdout", io.StringIO()), patch.object(sys, "stderr", io.StringIO()) as stderr:
            manager.return_value.submit.return_value = {"phase": "accepted"}
            self.assertEqual(task.main(), 0)
            self.assertEqual(self.query.call_count, 6)
            self.answers["initgroups"] = "operator 100 0\n"
            self.assertEqual(task.main(), 1)
            self.assertIn("root 组", stderr.getvalue())
            manager.assert_called_once()
            manager.return_value.submit.assert_called_once()
        self.mkdir.assert_not_called()
        self.assertTrue(all(call.kwargs["follow_symlinks"] is False for call in self.xattrs.call_args_list))

    # 附加组一次查询多个账号，缺行、错序或任一账号具有组 0 权限都必须拒绝。
    def test_each_account_requires_a_matching_supplementary_group_record(self):
        self.ordinary.append("service")
        self.answers["passwd"] += "service:x:2000:200::/:/bin/false\n"
        self.answers["initgroups"] = "operator   \nservice 200 27\n"
        self.assertTrue(task.preflight_environment())
        self.assertEqual(self.query.call_count, 3)
        for response in ("operator\n", "service 200\noperator\n", "operator\nservice 200 0\n"):
            self.answers["initgroups"] = response
            with self.subTest(response=response), self.assertRaisesRegex(ValueError, "root 组"):
                task.preflight_environment()

    # 本机 files 来源与空附加组合法，缺失的尾部只有安装阶段可以创建。
    def test_missing_tail_is_read_only_and_empty_supplementary_groups_are_valid(self):
        self.config = "# 本机身份\n passwd : files # 本地\ngroup: files\n"
        self.answers["initgroups"] = "operator   \n"
        self.entries[self.root] = None
        self.assertTrue(task.preflight_environment())
        self.mkdir.assert_not_called()
        with self.assertRaises(FileNotFoundError):
            task.ensure_running_helper(self.script)

    # 预检时缺失的目录若在安装时被替换为链接，必须在写入助手前拒绝。
    def test_installation_rechecks_concurrently_created_directory(self):
        self.entries[self.root] = None

        def replace_directory(**kwargs):
            self.entries[self.root] = self.info(0o755, kind=stat.S_IFLNK)
            raise FileExistsError()

        self.mkdir.side_effect = replace_directory
        with self.assertRaisesRegex(ValueError, "mskdsp-update"):
            task.ensure_helper_directories(create=True)
        self.mkdir.assert_called_once_with(mode=0o700)

    # 普通 0755 不依赖 NSS，安全上下文标签不是扩展 ACL。
    def test_strict_ancestors_need_no_identity_lookup(self):
        for entry in self.root.parents:
            self.entries[entry] = self.info(0o755)
        self.attributes[self.usr] = ["security.selinux"]
        self.config = ""
        self.assertFalse(task.preflight_environment())
        task.ensure_running_helper(self.script)
        self.query.assert_not_called()

    # 非 root 所有、非 root 可写组、其他用户可写和伪装目录不得触发例外。
    def test_untrusted_system_ancestor_rejected_before_identity_lookup(self):
        for info in (self.info(0o775, uid=1000), self.info(0o775, gid=100),
                     self.info(0o777), self.info(0o775, kind=stat.S_IFLNK), self.info(0o755, kind=stat.S_IFREG)):
            with self.subTest(info=info), self.assertRaisesRegex(ValueError, "usr"):
                self.entries[self.usr] = info
                task.preflight_environment()
        self.query.assert_not_called()

    # 访问 ACL、默认 ACL 和无法读取 ACL 均拒绝，不凭权限位推断可写主体。
    def test_extended_or_unknown_acl_rejected(self):
        for mode in (0o755, 0o775):
            self.entries[self.usr] = self.info(mode)
            for attribute in ("system.posix_acl_access", "system.posix_acl_default", "system.nfs4_acl"):
                with self.subTest(mode=mode, attribute=attribute), self.assertRaisesRegex(ValueError, "ACL"):
                    self.attributes[self.usr] = [attribute]
                    task.preflight_environment()
        self.xattrs.side_effect = OSError("读取失败")
        with self.assertRaisesRegex(ValueError, "ACL"):
            task.preflight_environment()
        self.query.assert_not_called()

    # root 组例外不得延伸至根目录、助手目录、状态目录、任务副本及助手文件。
    def test_writable_private_and_non_helper_paths_stay_forbidden(self):
        for entry in (self.usr.parent, self.root, task.STATE_ROOT.absolute()):
            with self.subTest(entry=entry), patch.dict(self.entries, {entry: self.info(0o775)}):
                with self.assertRaises(ValueError):
                    task.preflight_environment()
        for path in (self.script, task.STATE_ROOT.absolute() / "task/helper.py"):
            with self.subTest(path=path), patch.dict(self.entries, {path: self.info(0o775, kind=stat.S_IFREG)}):
                with self.assertRaises(ValueError):
                    task.ensure_running_helper(path)
        with self.assertRaises(ValueError):
            task.ensure_secure(self.usr / "local/unrelated")

    # 来源不受信、缺失、重复或使用复杂动作时，不能依据局部枚举通过检查。
    def test_incomplete_or_nonlocal_identity_sources_rejected(self):
        for config in ("passwd: files\n", "group: files\n", self.config + "group: files\n",
                       "passwd: files sss\ngroup: files\n", "passwd: files\ngroup: files\ninitgroups: ldap\n",
                       "passwd: files [NOTFOUND=return]\ngroup: files\n"):
            with self.subTest(config=config), self.assertRaisesRegex(ValueError, "root 组"):
                self.config = config
                task.preflight_environment()
        self.config = "passwd: files\ngroup: files\n"
        for info in (None, self.info(0o644, uid=100, kind=stat.S_IFREG), self.info(0o664, kind=stat.S_IFREG),
                     self.info(0o644, kind=stat.S_IFLNK)):
            with self.subTest(info=info), self.assertRaisesRegex(ValueError, "root 组"):
                self.entries[Path("/etc/nsswitch.conf").absolute()] = info
                task.preflight_environment()
        self.query.assert_not_called()

    # 即使账号查询本身能成功，也不能信任允许普通用户改写的本机账号库。
    def test_untrusted_account_files_are_rejected_before_query(self):
        for path, info in (("/etc", self.info(0o775, gid=100)), ("/etc", self.info(0o777)),
                           ("/etc/passwd", self.info(0o664, kind=stat.S_IFREG)),
                           ("/etc/group", self.info(0o644, kind=stat.S_IFLNK))):
            with self.subTest(path=path), patch.dict(self.entries, {Path(path).absolute(): info}):
                with self.assertRaisesRegex(ValueError, "账号.*权限"):
                    task.preflight_environment()
        self.query.assert_not_called()

    # 多次身份查询之间账号文件被替换时，不可合并两个版本的查询结果。
    def test_identity_file_replaced_during_group_check(self):
        def changed(command, **options):
            result = self.getent(command, **options)
            if command[1] == "group":
                self.entries[Path("/etc/group").absolute()] = self.info(0o644, kind=stat.S_IFREG, inode=2)
            return result

        self.query.side_effect = changed
        with self.assertRaisesRegex(ValueError, "账号配置发生变化"):
            task.preflight_environment()

    # 主组、显式成员、别名和动态附加组都能赋予组写权限，异常记录也不得放行。
    def test_untrusted_or_unknown_group_membership_rejected_without_disclosing_records(self):
        for database, response in (
            ("passwd", self.answers["passwd"].replace("1000:100", "1000:0")),
            ("passwd", "operator:x:1000:100::/:/bin/sh\n"), ("passwd", "broken"),
            ("group", "root:x:0:operator\n"), ("group", "root:x:0:\nalias:x:0:operator\n"),
            ("group", "root:x:0:missing\n"), ("group", "users:x:100:\n"),
            ("initgroups", "operator 100 0"), ("initgroups", "operator 10 invalid"),
            ("initgroups", "unexpected 100"), ("initgroups", ""), ("initgroups", "operator\noperator 0"),
        ):
            with self.subTest(database=database, response=response), patch.dict(self.answers, {database: response}):
                with self.assertRaisesRegex(ValueError, "root 组") as error:
                    task.preflight_environment()
                self.assertNotIn("operator", str(error.exception))
        for error in (OSError("operator"), task.subprocess.TimeoutExpired("operator", 1),
                      task.subprocess.CalledProcessError(1, "operator")):
            with self.subTest(error=error):
                self.query.side_effect = error
                with self.assertRaisesRegex(ValueError, "root 组") as caught:
                    task.preflight_environment()
                self.assertNotIn("operator", str(caught.exception))


class ReadOnlyRecoveryTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name) / "tasks"
        self.host = Path(self.tmp.name) / "host"
        self.op = str(uuid.uuid4())
        self.backend = MagicMock(unsafe=True)
        self.backend.scheduled.return_value = False

    def manager(self):
        return task.ReadOnlyTaskManager(self.root, self.host, self.backend, secure=False)

    # 目录不存在时只能报告不存在，不创建目录或调度任务。
    def test_missing_root_query_does_not_create_files(self):
        with self.assertRaisesRegex(ValueError, "LOWER_UPDATE_TASK_NOT_FOUND:"):
            self.manager().query(self.op)
        self.assertFalse(self.root.exists())
        self.backend.assert_idle.assert_called_once()
        self.backend.schedule.assert_not_called()

    def write_state(self, phase="accepted", operation=None, **fields):
        operation = operation or self.op
        folder = self.root / operation
        folder.mkdir(parents=True, exist_ok=True)
        data = {"operation_id": operation, "phase": phase, "message": "已受理", "expected_image_id": "sha256:" + "a" * 64, **fields}
        (folder / "state.json").write_text(json.dumps(data), encoding="utf-8")
        return folder / "state.json"

    # 已受理但调度中断的查询只给出说明，不改状态或重发旧安装。
    def test_accepted_query_never_reschedules_or_writes(self):
        state = self.write_state()
        before = state.read_bytes()
        result = self.manager().query(self.op)
        self.assertEqual(result["phase"], "accepted")
        self.assertIn("未自动", result["message"])
        self.assertEqual(state.read_bytes(), before)
        self.backend.schedule.assert_not_called()

    # 新旧任务的日志都按原记录查询，读取范围保留最后 8192 字节。
    def test_query_reads_new_and_legacy_log_tail(self):
        for in_host_log in (False, True):
            with self.subTest(in_host_log=in_host_log):
                operation = str(uuid.uuid4())
                fields = {"log_in_host": True} if in_host_log else {}
                state = self.write_state("succeeded", operation, **fields)
                log_root = self.host / "log" / "update" if in_host_log else self.root
                log = log_root / operation / "task.log"
                log.parent.mkdir(parents=True, exist_ok=True)
                tail = b"x" * 8188 + b"done"
                log.write_bytes(b"skip" + tail)
                before = state.read_bytes()

                self.assertEqual(self.manager().query(operation)["log_tail"], tail.decode())
                self.assertEqual(state.read_bytes(), before)
                self.assertEqual(log.read_bytes(), b"skip" + tail)

    # 其他活动或回退失败任务不能被任务不存在掩盖。
    def test_other_active_or_rollback_failed_blocks_not_found(self):
        for phase in ("accepted", "installing", "rolling_back", "rollback_failed"):
            with self.subTest(phase=phase):
                state = self.write_state(phase, str(uuid.uuid4()))
                with self.assertRaisesRegex(ValueError, "不能确认原任务不存在"):
                    self.manager().query(self.op)
                state.unlink()
                state.parent.rmdir()

    # 损坏的状态文件必须保留未知语义。
    def test_corrupt_state_does_not_become_not_found(self):
        state = self.write_state("succeeded", str(uuid.uuid4()))
        state.write_text("broken", encoding="utf-8")
        with self.assertRaises(Exception) as caught:
            self.manager().query(self.op)
        self.assertNotIn("LOWER_UPDATE_TASK_NOT_FOUND:", str(caught.exception))

    # 孤立任务目录代表受理未完成，不能直接结束本地记录。
    def test_incomplete_original_directory_is_not_not_found(self):
        (self.root / self.op).mkdir(parents=True)
        with self.assertRaisesRegex(ValueError, "不完整"):
            self.manager().query(self.op)

    # 安装进程存在或观察失败时不能报告任务不存在。
    def test_running_installer_blocks_not_found(self):
        self.backend.assert_idle.side_effect = RuntimeError("安装仍在执行")
        with self.assertRaisesRegex(RuntimeError, "安装仍在执行"):
            self.manager().query(self.op)

    # 预检检查已有祖先并保持缺失目录原样。
    def test_preflight_uses_readonly_existing_ancestor_validation(self):
        with patch.object(task, "ensure_secure_existing") as secure, patch.object(task.Backend, "environment_preflight") as environment, patch.object(task, "scan_business_sources", return_value=[]):
            task.preflight_environment()
        environment.assert_called_once()
        self.assertTrue(any(call.args[0] == Path("/usr/local/libexec/mskdsp-update") for call in secure.call_args_list))
        self.assertTrue(any(call.args[0] == Path("/var/lib/mskdsp-update") for call in secure.call_args_list))

    # 目录检查覆盖根目录，普通组可写的已有祖先必须拒绝。
    def test_existing_ancestor_group_write_rejected(self):
        info = MagicMock(st_uid=0, st_mode=stat.S_IFDIR | 0o755)
        unsafe = MagicMock(st_uid=0, st_gid=100, st_mode=stat.S_IFDIR | 0o775)
        def lookup(path):
            return unsafe if path == Path("/usr").absolute() else info
        with patch.object(Path, "lstat", lookup), patch.object(os, "listxattr", return_value=[], create=True):
            with self.assertRaisesRegex(ValueError, "usr"):
                task.ensure_secure_existing(Path("/usr/local/libexec/mskdsp-update"))

    # 显式关闭持久记录后，迟到的旧安装提交必须在受理前拒绝。
    def test_close_prevents_late_submission(self):
        self.backend.inspect.return_value = {'State': {'Running': True}, 'Image': 'sha256:' + 'a' * 64}
        manager = self.manager()
        manager.close(self.op, 'a' * 64, 'sha256:' + 'b' * 64)
        self.assertTrue((self.root / self.op / 'state.json').is_file())
        with self.assertRaisesRegex(ValueError, 'LOWER_UPDATE_TASK_REJECTED:'):
            task.TaskManager(self.root, backend=self.backend, secure=False).submit(self.op, Path('absent'), 'a' * 64, 'sha256:' + 'b' * 64)
        self.backend.schedule.assert_not_called()
        # 模拟旧版 submit 的完整兼容分支：身份相同的 failed 状态绝不调度。
        legacy = task.TaskManager(self.root, backend=self.backend, secure=False)
        data = legacy.state(self.op)
        self.assertEqual(data['package_sha256'], 'a' * 64)
        self.assertEqual(data['expected_image_id'], 'sha256:' + 'b' * 64)
        self.assertIn(data['phase'], task.TERMINAL)
        manager.close(self.op, 'a' * 64, 'sha256:' + 'b' * 64)
        with self.assertRaisesRegex(ValueError, 'LOWER_UPDATE_TASK_NOT_FOUND:'):
            manager.query(self.op)

    # 关闭记录写入失败撤销本次空目录，用户可重试，既有目录不得清理。
    def test_close_write_failure_remains_blocked(self):
        self.backend.inspect.return_value = {'State': {'Running': True}, 'Image': 'sha256:' + 'a' * 64}
        with patch.object(task, 'atomic_json', side_effect=OSError('模拟落盘失败')):
            with self.assertRaisesRegex(OSError, '落盘失败'):
                self.manager().close(self.op, 'a' * 64, 'sha256:' + 'b' * 64)
        with self.assertRaisesRegex(ValueError, 'LOWER_UPDATE_TASK_NOT_FOUND:'):
            self.manager().query(self.op)
        self.manager().close(self.op, 'a' * 64, 'sha256:' + 'b' * 64)
        self.assertTrue(self.manager().state(self.op)['closed'])

    # 已有提交锁被占用时只读查询不得宣称任务不存在。
    @unittest.skipIf(os.name == 'nt', '生产使用 Linux flock，共享锁验证在 Linux 执行')
    def test_busy_admission_lock_refuses_not_found(self):
        self.root.mkdir()
        with task.exclusive(self.root / 'admission.lock'):
            with self.assertRaisesRegex(ValueError, '锁正在占用'):
                self.manager().query(self.op)

    # 无任务时仍须检查 systemd 更新服务，不能只读空目录就结束。
    def test_active_systemd_unit_blocks_absence(self):
        backend = task.Backend()
        with patch.object(backend, 'command', return_value='mskdsp-update-old.service loaded active running'):
            with self.assertRaisesRegex(ValueError, '更新服务'):
                backend.assert_idle()

    # 完整祖先中的符号链接即使 root 所有也必须拒绝。
    def test_secure_ancestor_symlink_rejected(self):
        info = MagicMock(st_uid=0, st_mode=stat.S_IFDIR | 0o755)
        link = MagicMock(st_uid=0, st_mode=stat.S_IFLNK | 0o755)
        with patch.object(Path, 'lstat', lambda path: link if path == Path('/usr').absolute() else info), \
                patch.object(os, "listxattr", return_value=[], create=True):
            with self.assertRaisesRegex(ValueError, "usr"):
                task.ensure_secure_existing(Path('/usr/local/libexec/mskdsp-update'))

    # 原任务已存在、容器停止或镜像不合法时禁止结束。
    def test_close_refuses_existing_task_and_unhealthy_container(self):
        self.write_state('succeeded')
        with self.assertRaisesRegex(ValueError, '已存在'):
            self.manager().close(self.op, 'a' * 64, 'sha256:' + 'b' * 64)
        state = self.root / self.op / 'state.json'
        state.unlink()
        state.parent.rmdir()
        for snapshot in ({'State': {'Running': False}, 'Image': 'sha256:' + 'a' * 64}, {'State': {'Running': True}, 'Image': 'bad'}):
            self.backend.inspect.return_value = snapshot
            with self.assertRaisesRegex(ValueError, '容器'):
                self.manager().close(self.op, 'a' * 64, 'sha256:' + 'b' * 64)
        self.assertFalse((self.root / self.op / 'state.json').exists())


if __name__ == "__main__":
    unittest.main()
