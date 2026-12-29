#!/usr/bin/env bash
# 仅在 GitHub 托管临时主机上准备原生工具链，不在开发工作机安装依赖。
set -euo pipefail
[[ "${GITHUB_ACTIONS:-}" == true && "${RUNNER_ENVIRONMENT:-}" == github-hosted ]] \
  || { echo '错误：工具准备仅允许 GitHub 托管 Runner' >&2; exit 1; }
case "${ARCH:-}:$(uname -m)" in
  x64:x86_64|arm64:aarch64|arm64:arm64) ;;
  *) echo '错误：Runner 必须与目标原生架构一致' >&2; exit 1 ;;
esac
# 给依赖冷构建和独立调试符号留出空间，充足时避免遍历删除预装 SDK。
available_kib="$(df -k --output=avail . | awk 'NR == 2 {print $1}')"
[[ "$available_kib" =~ ^[0-9]+$ ]] || { echo '错误：无法确认构建工作区的可用空间' >&2; exit 1; }
echo "构建工作区可用空间 $available_kib KiB，预装 SDK 清理阈值 40 GiB"
if (( available_kib < 40 * 1024 * 1024 )); then
  echo '释放托管临时主机的预装 SDK 空间，保留系统及 Docker'
  sudo rm -rf -- /usr/share/dotnet /usr/local/lib/android /opt/ghc
else
  echo '工作区空间充足，跳过预装 SDK 清理'
fi
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  gcc-14 g++-14 cmake ninja-build ccache curl unzip zip tar \
  pkg-config autoconf automake libtool bison flex python3 python3-venv
echo '原生构建工具准备完成'
gcc-14 --version
g++-14 --version
df -h . /dev/shm
