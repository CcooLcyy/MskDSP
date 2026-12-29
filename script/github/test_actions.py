"""检查托管双架构流水线的并行、失败门禁和发布权限边界。"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]


class HostedActionsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = yaml.safe_load((ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8"))
        cls.jobs = cls.workflow["jobs"]

    # 两个原生架构独立调度，一边失败不得取消另一边的验证。
    def test_architectures_build_and_test_independently(self):
        build = self.jobs["build"]
        self.assertNotIn("needs", build)
        self.assertIs(build["strategy"]["fail-fast"], False)
        self.assertNotEqual(build["strategy"].get("max-parallel"), 1)
        runners = {row["arch"]: row["runner"] for row in build["strategy"]["matrix"]["include"]}
        self.assertEqual(runners, {"x64": "ubuntu-24.04", "arm64": "ubuntu-24.04-arm"})
        scripts = "\n".join(step.get("run", "") for step in build["steps"])
        self.assertIn('build_lower.sh build "${ARCH}"', scripts)
        self.assertIn('build_lower.sh test "${ARCH}"', scripts)
        self.assertNotIn("cross-build", scripts)
        self.assertIn("tar ", scripts)
        self.assertNotIn("--exclude='package/configPusher*_test'", scripts)
        for path in ("module/libConfigPusher.so*", "lib/libConfigPusher.so*"):
            self.assertIn(f"--exclude='package/{path}'", scripts)
        self.assertEqual(build["env"]["LOWER_PARALLEL_SYMBOL_ARCHIVE"], "1")
        self.assertLess(scripts.index("build_lower.sh build"), scripts.index("build_lower.sh test"))

    # 用命令替身检查空间阈值两侧的行为，不在契约检查机上实际清理 SDK 或安装工具。
    def test_hosted_disk_cleanup_is_conditional(self):
        script = ROOT / "script/github/prepare_hosted.sh"
        with tempfile.TemporaryDirectory() as directory:
            commands = {
                "uname": "echo x86_64",
                "df": 'printf "Avail\\n%s\\n" "$FREE_KIB"',
                "sudo": 'echo "sudo $*"',
                "gcc-14": "echo gcc-14",
                "g++-14": "echo g++-14",
            }
            for name, body in commands.items():
                command = Path(directory) / name
                command.write_text("#!/bin/sh\n" + body + "\n", encoding="utf-8")
                command.chmod(0o755)
            threshold = 40 * 1024 * 1024
            for remaining in (threshold - 1, threshold, threshold + 1, "invalid"):
                with self.subTest(remaining=remaining):
                    env = os.environ | {
                        "PATH": directory + os.pathsep + os.environ["PATH"], "GITHUB_ACTIONS": "true",
                        "RUNNER_ENVIRONMENT": "github-hosted", "ARCH": "x64", "FREE_KIB": str(remaining),
                    }
                    result = subprocess.run(["bash", str(script)], env=env, capture_output=True, text=True, timeout=5)
                    if remaining == "invalid":
                        self.assertNotEqual(result.returncode, 0)
                        self.assertNotIn("sudo ", result.stdout)
                        continue
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual("sudo rm -rf" in result.stdout, remaining < threshold)
                    self.assertIn("sudo apt-get install", result.stdout)
                    self.assertIn("原生构建工具准备完成", result.stdout)

    # 依赖与编译缓存独立更新，回退不能跨架构、编译器、基线或 triplet。
    def test_cache_scopes_and_read_only_migration(self):
        steps = {step["id"]: step for step in self.jobs["build"]["steps"] if "id" in step}
        scope = steps["cache_scope"]["run"]
        for marker in ("ARCH", "gcc-14 -dumpfullversion", "vcpkg-configuration.json",
                       "cmake/vcpkg-triplets/**", "git ls-tree HEAD", "protobuf", "platform-proto"):
            self.assertIn(marker, scope)
        paths = [".cache/vcpkg/${{ matrix.arch }}/downloads", ".cache/vcpkg/${{ matrix.arch }}/archives",
                 ".cache/ccache/${{ matrix.arch }}"]
        names = ("downloads", "archives", "ccache")
        for key, path in zip(names, paths):
            step = steps[key]
            self.assertTrue(step["uses"].startswith("actions/cache@"))
            settings = step["with"]
            self.assertEqual(settings["path"], path)
            prefix = "lower-" + key + "-${{ steps.cache_scope.outputs.scope }}-"
            self.assertEqual(settings["restore-keys"].strip(), prefix)
            self.assertTrue(settings["key"].startswith(prefix))
            self.assertIn("hashFiles('vcpkg.json')", settings["key"])
            self.assertNotIn("github.run_", settings["key"])
            self.assertEqual("steps.cache_scope.outputs.sources" in settings["key"], key == "ccache")
        legacy = steps["legacy"]
        self.assertTrue(legacy["uses"].startswith("actions/cache/restore@"))
        self.assertEqual(legacy["with"]["path"].splitlines(), paths)
        self.assertIn("lower-native-${{ matrix.arch }}-gcc14-v1-", legacy["with"]["restore-keys"])
        self.assertIn("hashFiles('vcpkg*.json', 'cmake/vcpkg-triplets/**')", legacy["with"]["restore-keys"])
        self.assertEqual(legacy["if"], " && ".join(f"steps.{key}.outputs.cache-hit == ''" for key in names))

    # 只有两架构编译测试和独立检查全部成功后才打包，发布同时依赖双架构包。
    def test_package_and_publish_keep_all_success_gates(self):
        package = self.jobs["package"]
        self.assertEqual(set(package["needs"]), {"build", "checks"})
        self.assertEqual(package["env"]["LOWER_PACKAGE_BACKEND"], "local-docker")
        for name in ("publish-ci", "publish-stable"):
            job = self.jobs[name]
            self.assertEqual(set(job["needs"]), {"package", "checks"})
            self.assertNotIn("always()", str(job.get("if", "")))
            self.assertIs(job["concurrency"]["cancel-in-progress"], False)
            self.assertEqual(job["environment"], "ci")

    # 正式包仅保护标签发布 ARM64，维护线和历史 Beta 不覆盖主干 CI。
    def test_release_routes_and_secret_boundaries(self):
        events = self.workflow.get("on", self.workflow.get(True))
        self.assertEqual(set(events), {"push", "workflow_dispatch"})
        self.assertNotIn("beta/**", events["push"]["branches"])
        ci = self.jobs["publish-ci"]
        self.assertIn("github.ref_type == 'branch'", ci["if"])
        self.assertIn("github.ref_name == 'master'", ci["if"])
        self.assertIn("github.ref_name == 'main'", ci["if"])
        self.assertNotIn("release/", ci["if"])
        stable = self.jobs["publish-stable"]
        self.assertIn("github.ref_type == 'tag'", stable["if"])
        self.assertIn("github.ref_protected", stable["if"])
        self.assertEqual(stable["env"]["LOWER_JOB_ARCH"], "arm64")
        self.assertEqual(self.workflow["permissions"], {"contents": "read"})
        self.assertNotIn("concurrency", self.workflow)
        for name in ("build", "checks", "package"):
            self.assertNotIn("PLATFORM_UPLOAD_TOKEN", str(self.jobs[name]))

    # 正式 ARM64 安装包使用 1800 秒单次流式上传时限。
    def test_stable_arm64_publish_stream_upload_timeout(self):
        job = self.jobs["publish-stable"]
        publish = next(step for step in job["steps"] if step.get("run") == "bash script/github/publish.sh")
        self.assertEqual(publish["env"]["PLATFORM_STREAM_UPLOAD_TIMEOUT"], "1800")

    # 单架构补发优先使用本次归档，缺失时只使用同运行、同架构的历史归档。
    def test_ci_publish_selects_frozen_package_on_job_rerun(self):
        job = self.jobs["publish-ci"]
        select_package = next(step for step in job["steps"] if step.get("id") == "package")
        download = next(step for step in job["steps"] if "download-artifact" in step.get("uses", ""))
        publish = next(step for step in job["steps"] if step.get("run") == "bash script/github/publish.sh")
        self.assertEqual(download["with"]["name"], "${{ steps.package.outputs.name }}")
        self.assertEqual(download["with"]["run-id"], "${{ github.run_id }}")
        self.assertEqual(publish["env"]["LOWER_PACKAGE_RUN_ATTEMPT"], "${{ steps.package.outputs.attempt }}")
        self.assertEqual(publish["env"]["PLATFORM_STREAM_UPLOAD_TIMEOUT"], "300")
        with tempfile.TemporaryDirectory() as directory:
            gh = Path(directory) / "gh"
            gh.write_text('#!/usr/bin/env bash\nprintf "%s\\n" "$TEST_ARTIFACT_NAMES"\n', encoding="utf-8")
            gh.chmod(0o755)
            output = Path(directory) / "output"
            other_packages = ["lower-package-arm64-100-2", "lower-package-x64-99-2", "lower-package-x64-100-3"]
            for available, expected in (([1, 2], 2), ([1], 1), ([], None)):
                with self.subTest(available=available):
                    output.write_text("", encoding="utf-8")
                    names = other_packages + [f"lower-package-x64-100-{attempt}" for attempt in available]
                    environment = os.environ | {
                        "PATH": directory + os.pathsep + os.environ["PATH"], "GITHUB_REPOSITORY": "owner/repo",
                        "GITHUB_RUN_ID": "100", "GITHUB_RUN_ATTEMPT": "2", "LOWER_JOB_ARCH": "x64",
                        "GITHUB_OUTPUT": str(output), "TEST_ARTIFACT_NAMES": "\n".join(names),
                    }
                    result = subprocess.run(["bash", "-c", select_package["run"]], env=environment,
                                            capture_output=True, text=True, timeout=5)
                    if expected is None:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertEqual(output.read_text(encoding="utf-8"), "")
                    else:
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(output.read_text(encoding="utf-8"),
                                         f"name=lower-package-x64-100-{expected}\nattempt={expected}\n")

    # 日志即使失败也保留，不能用继续执行标志把测试失败改判成功。
    def test_failure_evidence_is_retained_without_masking_failures(self):
        for name in ("build", "checks", "package"):
            job = self.jobs[name]
            self.assertNotIn("continue-on-error", job)
            self.assertTrue(any(step.get("if") == "always()" and "upload-artifact" in step.get("uses", "")
                                for step in job["steps"]))
            for step in job["steps"]:
                self.assertNotIn("continue-on-error", step)


if __name__ == "__main__":
    unittest.main()
