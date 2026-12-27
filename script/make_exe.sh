#!/usr/bin/env bash
set -euo pipefail

usage() {
  echo "用法: $0 [镜像tar包路径|版本号]" >&2
  exit 1
}

die() {
  echo "Error: $*" >&2
  exit 1
}

extract_version_from_tar() {
  local tar_path="$1"
  local repo_tag=""
  if ! repo_tag="$(
    python3 - "${tar_path}" <<'PY'
import json
import sys
import tarfile

tar_path = sys.argv[1]
try:
    # 输入必须为原始镜像 tar，避免对已压缩输入再次压缩生成错误载荷。
    with tarfile.open(tar_path, "r:") as tf:
        try:
            mf = tf.extractfile("manifest.json")
        except KeyError:
            mf = None
        if mf is None:
            sys.exit("原始镜像 tar 缺少 manifest.json")
        manifest = json.load(mf)
except (tarfile.TarError, OSError) as error:
    sys.exit(f"发布输入必须为未压缩原始镜像 tar，不支持 gzip/bzip2/xz 等压缩输入: {error}")

if not isinstance(manifest, list) or not manifest:
    sys.exit(1)

repo_tags = manifest[0].get("RepoTags") or []
if not repo_tags or not repo_tags[0]:
    sys.exit(1)

print(repo_tags[0])
PY
  )"; then
    die "无法从 tar 包中提取镜像标签: ${tar_path}"
  fi

  if [[ "${repo_tag}" != *:* ]]; then
    die "tar 包中的镜像标签格式不正确: ${repo_tag}"
  fi

  printf '%s\n' "${repo_tag##*:}"
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
PACKAGE_DIR="${PROJECT_ROOT}/package"

INPUT_ARG=""
if [[ $# -eq 0 ]]; then
  VERSION_FILE="${PROJECT_ROOT}/VERSION"
  if [[ ! -f "${VERSION_FILE}" ]]; then
    die "未找到版本文件: ${VERSION_FILE}"
  fi
  INPUT_ARG="$(
    awk '
      {
        sub(/\r$/, "")
        gsub(/^[[:space:]]+|[[:space:]]+$/, "", $0)
        if ($0 != "") {
          print $0
          exit
        }
      }
    ' "${VERSION_FILE}"
  )"
  if [[ -z "${INPUT_ARG}" ]]; then
    die "版本文件内容为空: ${VERSION_FILE}"
  fi
  echo "未传入参数，默认使用版本文件 ${VERSION_FILE} 中的版本: ${INPUT_ARG}"
elif [[ $# -eq 1 ]]; then
  INPUT_ARG="$1"
else
  usage
fi

rm -rf "${PACKAGE_DIR}/module"
rm -rf "${PACKAGE_DIR}/lib"
echo "清理旧的 package/module 和 package/lib 目录"
rm -rf "${PACKAGE_DIR}/log"
rm -rf "${PACKAGE_DIR}/socket"
echo "清理旧的 package/log 和 package/socket 目录"
rm -rf "${PACKAGE_DIR}/debug"
echo "清理旧的 package/debug 目录"

INPUT_TAR=""
VERSION=""
if [[ -f "${INPUT_ARG}" ]]; then
  INPUT_TAR="${INPUT_ARG}"
  VERSION="$(extract_version_from_tar "${INPUT_TAR}")"
else
  if [[ "${INPUT_ARG}" == *"/"* || "${INPUT_ARG}" == *.tar ]]; then
    die "Input tar not found: ${INPUT_ARG}"
  fi
  VERSION="${INPUT_ARG}"
  MAKE_IMAGE_SCRIPT="${SCRIPT_DIR}/make_image.sh"
  if [[ ! -f "${MAKE_IMAGE_SCRIPT}" ]]; then
    die "make_image.sh not found: ${MAKE_IMAGE_SCRIPT}"
  fi
  bash "${MAKE_IMAGE_SCRIPT}" "${VERSION}"
  INPUT_TAR="${PROJECT_ROOT}/images/mskdsp-${VERSION}.tar"
  if [[ ! -f "${INPUT_TAR}" ]]; then
    die "Generated tar not found: ${INPUT_TAR}"
  fi
fi

OUTPUT_PATH="${PROJECT_ROOT}/images/mskdsp-${VERSION}"

mkdir -p "$(dirname "${OUTPUT_PATH}")"

cat > "${OUTPUT_PATH}" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

SCRIPT_NAME="$(basename "$0")"
CONTAINER_NAME="mskdsp"
HOST_DIR="/data/mskdsp"
CONTAINER_DIR="/opt/mskdsp"
IMAGE_TAG=""
IMAGE_ID=""
IMAGE_MANIFEST_ID=""
LOCAL_IMAGE_ID=""
PAYLOAD_TAR=""
PAYLOAD_TMP_DIR=""
INSTALL_STAGING_DIR=""
INSTALL_SWITCH_STARTED=0
CLEANUP_REPO=0
IMAGE_REPO=""
# 宿主机独立更新器识别此标记；仅受管理模式保留回退镜像。
MSKDSP_MANAGED_UPDATE_V1=1
# 受管理任务用此专用退出码识别尚未发起停止的失败。
MSKDSP_PREPARE_FAILURE_EXIT_V1=78

usage() {
  cat <<USAGE
Usage: ${SCRIPT_NAME} start [-- <docker run extra args>]
       ${SCRIPT_NAME} stop
USAGE
}

die() {
  echo "Error: $*" >&2
  exit 1
}

require_cmd() {
  command -v "$1" >/dev/null 2>&1 || die "Missing command: $1"
}

cleanup_payload() {
  if [[ -n "${PAYLOAD_TAR}" && -f "${PAYLOAD_TAR}" ]]; then
    rm -f "${PAYLOAD_TAR}"
  fi
  if [[ -n "${PAYLOAD_TMP_DIR}" ]]; then
    rmdir "${PAYLOAD_TMP_DIR}" 2>/dev/null || true
  fi
  PAYLOAD_TAR=""
  PAYLOAD_TMP_DIR=""
}

payload_start_line() {
  awk '/^__ARCHIVE_BELOW__$/ {print NR+1; exit 0;}' "$0"
}

extract_payload() {
  local start_line
  start_line="$(payload_start_line)"
  if [[ -z "${start_line}" ]]; then
    die "安装包缺少压缩载荷分界标记，请重新下载安装包"
  fi
  PAYLOAD_TMP_DIR="$(mktemp -d)"
  PAYLOAD_TAR="${PAYLOAD_TMP_DIR}/image.tar.gz"
  tail -n +"${start_line}" "$0" > "${PAYLOAD_TAR}"
  echo "开始检查 gzip 压缩载荷完整性，不生成未压缩镜像临时文件"
  if ! python3 - "${PAYLOAD_TAR}" <<'PY'
import sys
import zlib

MAX_ARCHIVE_BYTES = 4 * 1024 * 1024 * 1024

try:
    with open(sys.argv[1], "rb") as source:
        if source.read(2) != b"\x1f\x8b":
            sys.exit("安装包载荷必须为 gzip，旧裸 tar 安装包不再支持，请重新下载")
        source.seek(0)
        compressed = zlib.decompressobj(wbits=31)
        total = 0
        # 单成员解压必须读到流尾部校验 CRC，拒绝额外成员、尾随字节和超大镜像。
        for chunk in iter(lambda: source.read(64 * 1024), b""):
            if compressed.eof:
                sys.exit("gzip 压缩载荷含多成员或尾随数据，请重新下载安装包")
            while chunk:
                output = compressed.decompress(chunk, max_length=1024 * 1024)
                total += len(output)
                if total > MAX_ARCHIVE_BYTES:
                    sys.exit("gzip 镜像解压后大小超过 4 GiB 限制，请重新下载安装包")
                chunk = compressed.unconsumed_tail
                if compressed.unused_data:
                    sys.exit("gzip 压缩载荷含多成员或尾随数据，请重新下载安装包")
        if not compressed.eof or compressed.unused_data or compressed.unconsumed_tail:
            sys.exit("gzip 压缩载荷被截断或含未消费数据，请重新下载安装包")
except (OSError, EOFError, zlib.error) as error:
    sys.exit(f"gzip 压缩载荷损坏或截断，请重新下载安装包: {error}")
PY
  then
    die "安装包压缩载荷校验失败，未加载镜像或替换既有业务容器"
  fi
  echo "gzip 压缩载荷完整性校验通过"
}

parse_manifest() {
  local tar_path="$1"
  local parsed
  if ! parsed="$(python3 - "${tar_path}" <<'PY'
import hashlib
import json
import platform as host_platform
import re
import sys
import tarfile

def read_file(tf, name):
    members = [member for member in tf.getmembers() if member.name == name]
    if len(members) != 1:
        sys.exit(f"归档元数据缺失或包含重复路径: {name}")
    member = members[0]
    if not member.isfile():
        sys.exit(f"归档内容不是普通文件: {name}")
    if member.size > 1024 * 1024:
        sys.exit(f"归档元数据超过 1 MiB 限制: {name}")
    return tf.extractfile(member).read()


tar_path = sys.argv[1]
try:
    with tarfile.open(tar_path, "r:*") as tf:
        manifest = json.loads(read_file(tf, "manifest.json"))
        if not isinstance(manifest, list) or len(manifest) != 1:
            sys.exit("安装归档必须只包含一个镜像，不能自动选择多镜像或多平台")
        entry = manifest[0]
        config_path = entry.get("Config") or ""
        match = re.fullmatch(r"(?:blobs/sha256/)?([0-9a-fA-F]{64})(?:\.json)?", config_path)
        if not match:
            sys.exit(f"镜像配置路径格式不合法: {config_path}")
        config_data = read_file(tf, config_path)
        config_hash = hashlib.sha256(config_data).hexdigest()
        if config_hash != match.group(1).lower():
            sys.exit(f"镜像配置内容摘要与归档路径不一致: {config_path}")
        config = json.loads(config_data)
        config_id = "sha256:" + config_hash
        repo_tags = entry.get("RepoTags") or []
        repo_tag = repo_tags[0] if repo_tags else ""
        if not isinstance(repo_tag, str) or ":" not in repo_tag or re.search(r"\s", repo_tag):
            sys.exit("归档缺少合法的镜像标签")

        manifest_id = ""
        if "index.json" in tf.getnames():
            index = json.loads(read_file(tf, "index.json"))
            descriptors = index.get("manifests") or []
            if len(descriptors) != 1:
                sys.exit("OCI 索引必须只包含一个镜像，不能自动选择多镜像或多平台")
            descriptor = descriptors[0]
            manifest_id = descriptor.get("digest", "")
            if not re.fullmatch(r"sha256:[0-9a-f]{64}", manifest_id):
                sys.exit("OCI manifest 摘要格式不合法")
            manifest_data = read_file(tf, "blobs/sha256/" + manifest_id[7:])
            if "sha256:" + hashlib.sha256(manifest_data).hexdigest() != manifest_id:
                sys.exit("OCI manifest 内容摘要与索引不一致")
            image_manifest = json.loads(manifest_data)
            if image_manifest.get("config", {}).get("digest") != config_id:
                sys.exit("OCI manifest 未指向安装归档中的镜像配置")
            platform = descriptor.get("platform") or {}
            for field in ("os", "architecture"):
                if field in platform and platform[field] != config.get(field):
                    sys.exit(f"OCI 索引的平台信息与镜像配置不一致: {field}")
            if "variant" in platform and "variant" in config and platform["variant"] != config["variant"]:
                sys.exit("OCI 索引的平台变体与镜像配置不一致")
        print(config_id)
        print(repo_tag)
        print(manifest_id)
        # 平台数据来自已通过摘要校验的 config；别名统一后仅允许本机 Linux ARM64/x64。
        def normalize_arch(value):
            aliases = {"aarch64": "arm64", "arm64": "arm64", "amd64": "x64",
                       "x86_64": "x64", "x64": "x64"}
            return aliases.get(value.strip().lower()) if isinstance(value, str) else None

        def platform_label(os_name, architecture):
            return f"{os_name or '未知'}/{architecture or '未知'}"

        image_os = config.get("os")
        image_arch = config.get("architecture")
        image_platform = platform_label(image_os, image_arch)
        host_os = ""
        host_arch = ""
        try:
            host_os = host_platform.system()
            host_arch = host_platform.machine()
        except (OSError, ValueError) as error:
            sys.exit(f"宿主机平台 {platform_label(host_os, host_arch)}，安装包平台 {image_platform}；"
                     f"平台探测失败，已停止安装: {error}")
        platforms = f"宿主机平台 {platform_label(host_os, host_arch)}，安装包平台 {image_platform}"
        normalized_host = normalize_arch(host_arch)
        normalized_image = normalize_arch(image_arch)
        if (not isinstance(host_os, str) or host_os.strip().lower() != "linux"
                or not isinstance(image_os, str) or image_os.strip().lower() != "linux"
                or normalized_host is None or normalized_image is None):
            sys.exit(f"{platforms}；平台未知或不支持，仅支持 Linux ARM64/x64，已停止安装")
        if normalized_host != normalized_image:
            sys.exit(f"{platforms}；架构不匹配，已停止安装，请使用与宿主机架构一致的安装包")
        print(f"安装平台校验通过：{platforms}")
except (KeyError, ValueError, TypeError, AttributeError, tarfile.TarError, OSError) as error:
    sys.exit(f"解析镜像归档失败: {error}")
PY
)"
  then
    die "安装包镜像身份校验失败"
  fi

  local repo_tag
  IMAGE_ID="$(printf '%s\n' "${parsed}" | sed -n '1p')"
  repo_tag="$(printf '%s\n' "${parsed}" | sed -n '2p')"
  IMAGE_MANIFEST_ID="$(printf '%s\n' "${parsed}" | sed -n '3p')"
  if [[ -z "${IMAGE_ID}" || -z "${repo_tag}" ]]; then
    die "镜像归档缺少配置摘要或镜像标签"
  fi

  IMAGE_TAG="${repo_tag}"
  IMAGE_REPO="${IMAGE_TAG%:*}"
  echo "安装包镜像配置摘要: ${IMAGE_ID}，关联 manifest 摘要: ${IMAGE_MANIFEST_ID:-无}"
  printf '%s\n' "${parsed}" | sed -n '4p'
}

saved_image_config_id() {
  local parser
  parser="$(cat <<'PY'
import hashlib
import json
import re
import sys
import tarfile

try:
    hashes = {}
    manifest = None
    with tarfile.open(fileobj=sys.stdin.buffer, mode="r|*") as tf:
        for member in tf:
            if not member.isfile():
                continue
            if member.name == "manifest.json":
                if manifest is not None:
                    sys.exit("本机镜像导出包含重复的镜像清单")
                if member.size > 1024 * 1024:
                    sys.exit("本机镜像清单超过 1 MiB 限制")
                manifest = json.load(tf.extractfile(member))
            elif re.fullmatch(r"(?:blobs/sha256/)?[0-9a-fA-F]{64}(?:\.json)?", member.name):
                if member.name in hashes:
                    sys.exit("本机镜像导出包含重复的镜像配置路径")
                digest = hashlib.sha256()
                source = tf.extractfile(member)
                for chunk in iter(lambda: source.read(1024 * 1024), b""):
                    digest.update(chunk)
                hashes[member.name] = digest.hexdigest()
    for chunk in iter(lambda: sys.stdin.buffer.read(1024 * 1024), b""):
        pass
    if not isinstance(manifest, list) or len(manifest) != 1:
        sys.exit("本机镜像导出必须只包含一个镜像")
    config_path = manifest[0].get("Config", "")
    match = re.fullmatch(r"(?:blobs/sha256/)?([0-9a-fA-F]{64})(?:\.json)?", config_path)
    if not match or hashes.get(config_path) != match.group(1).lower():
        sys.exit("本机镜像导出的配置摘要校验失败")
    print("sha256:" + hashes[config_path])
except (KeyError, ValueError, TypeError, AttributeError, tarfile.TarError, OSError) as error:
    sys.exit(f"解析本机镜像导出失败: {error}")
PY
)"
  docker image save "$1" | python3 -c "${parser}"
}

image_matches_payload() {
  local local_id="$1"
  local config_id
  [[ -n "${local_id}" ]] || return 1
  if [[ "${local_id}" == "${IMAGE_ID}" || ( -n "${IMAGE_MANIFEST_ID}" && "${local_id}" == "${IMAGE_MANIFEST_ID}" ) ]]; then
    echo "本机镜像身份已与安装包关联: ${local_id}"
    return 0
  fi
  echo "本机镜像身份 ${local_id} 无法直接关联，正在流式核对镜像配置摘要"
  if ! config_id="$(saved_image_config_id "${local_id}")"; then
    echo "警告: 无法验证本机镜像配置摘要" >&2
    return 1
  fi
  echo "本机镜像配置摘要: ${config_id}，安装包配置摘要: ${IMAGE_ID}"
  [[ "${config_id}" == "${IMAGE_ID}" ]]
}

load_image_if_needed() {
  local existing_id
  existing_id="$(docker image inspect --format '{{.Id}}' "${IMAGE_TAG}" 2>/dev/null || true)"
  if image_matches_payload "${existing_id}"; then
    echo "镜像配置相同，跳过加载: ${IMAGE_TAG}"
    LOCAL_IMAGE_ID="${existing_id}"
    cleanup_payload
    return 0
  fi

  echo "镜像配置尚未匹配，Docker 正在直接加载 gzip 压缩镜像: ${IMAGE_TAG}"
  if ! docker load -i "${PAYLOAD_TAR}" >/dev/null; then
    die "加载安装包镜像失败，未替换既有业务容器"
  fi
  CLEANUP_REPO=1
  local new_id
  new_id="$(docker image inspect --format '{{.Id}}' "${IMAGE_TAG}" 2>/dev/null || true)"
  if ! image_matches_payload "${new_id}"; then
    die "加载后的镜像身份仍与安装包不一致，未替换既有业务容器"
  fi
  LOCAL_IMAGE_ID="${new_id}"
  if [[ "${MSKDSP_MANAGED_UPDATE:-0}" != "1" && -n "${existing_id}" && -n "${new_id}" && "${existing_id}" != "${new_id}" ]]; then
    docker rmi "${existing_id}" >/dev/null 2>&1 || true
  fi

  cleanup_payload
}

cleanup_repo_tags() {
  if [[ "${MSKDSP_MANAGED_UPDATE:-0}" == "1" ]]; then
    echo "受管理更新保留既有镜像，由宿主机任务在验证成功后轮换恢复材料"
    return 0
  fi
  if [[ "${CLEANUP_REPO}" -ne 1 || -z "${IMAGE_REPO}" ]]; then
    return 0
  fi
  while IFS= read -r tag; do
    [[ -n "${tag}" ]] || continue
    if [[ "${tag}" != "${IMAGE_TAG}" ]]; then
      docker rmi "${tag}" >/dev/null 2>&1 || true
    fi
  done < <(docker images --format '{{.Repository}}:{{.Tag}}' "${IMAGE_REPO}" 2>/dev/null | sort -u)
}

stage_module_dir() {
  local staged_module="${INSTALL_STAGING_DIR}/module"
  local init_name="mskdsp-init-$$"
  mkdir "${staged_module}"
  docker create --name "${init_name}" "${LOCAL_IMAGE_ID}" >/dev/null
  if ! docker cp "${init_name}:${CONTAINER_DIR}/module/." "${staged_module}/"; then
    docker rm -f "${init_name}" >/dev/null 2>&1 || true
    die "从镜像暂存模块失败，未替换既有业务容器"
  fi
  docker rm "${init_name}" >/dev/null
  [[ -n "$(ls -A -- "${staged_module}")" ]] \
    || die "镜像中的模块目录为空，未替换既有业务容器"
}

stage_default_conf() {
  local staged_conf="${INSTALL_STAGING_DIR}/conf"
  local staged_config="${staged_conf}/module_manager.jsonc"
  local init_name="mskdsp-conf-init-$$"
  mkdir "${staged_conf}"
  if ! docker create --name "${init_name}" "${LOCAL_IMAGE_ID}" >/dev/null; then
    die "创建配置同步临时容器失败: ${init_name}"
  fi
  if ! docker cp "${init_name}:${CONTAINER_DIR}/conf/." "${staged_conf}/"; then
    docker rm -f "${init_name}" >/dev/null 2>&1 || true
    die "从镜像暂存默认配置失败，未替换既有业务容器"
  fi
  if ! docker rm "${init_name}" >/dev/null 2>&1; then
    echo "警告: 清理配置同步临时容器失败，可稍后手动删除: ${init_name}" >&2
  fi
  if [[ -L "${staged_config}" || ! -f "${staged_config}" || ! -s "${staged_config}" ]]; then
    die "镜像中的模块启动策略无效，未替换既有业务容器: ${CONTAINER_DIR}/conf/module_manager.jsonc"
  fi
}

switch_module_dir() {
  local module_dir="${HOST_DIR}/module"
  if [[ -e "${module_dir}" || -L "${module_dir}" ]]; then
    mv -T -- "${module_dir}" "${INSTALL_STAGING_DIR}/previous-module" \
      || die "暂存既有模块目录失败: ${module_dir}"
  fi
  mv -T -- "${INSTALL_STAGING_DIR}/module" "${module_dir}" \
    || die "切换模块目录失败: ${module_dir}"
  echo "已从镜像同步模块目录: ${module_dir}"
}

restore_previous_module_dir() {
  local previous_module="${INSTALL_STAGING_DIR}/previous-module"
  # 候选目录仍在暂存位置，说明切换尚未完成。
  if [[ ! -d "${INSTALL_STAGING_DIR}/module" || ( ! -e "${previous_module}" && ! -L "${previous_module}" ) ]]; then
    return 0
  fi
  local module_dir="${HOST_DIR}/module"
  if [[ -e "${module_dir}" || -L "${module_dir}" ]] || ! mv -T -- "${previous_module}" "${module_dir}"; then
    echo "错误: 恢复既有模块目录失败，旧模块保留在: ${previous_module}" >&2
    return 1
  fi
  echo "已恢复既有模块目录: ${module_dir}"
}

apply_runtime_files() {
  local conf_dir="${HOST_DIR}/conf"
  switch_module_dir
  mkdir -p "${conf_dir}"
  local conf_entries
  conf_entries="$(ls -A "${conf_dir}")"
  if [[ -z "${conf_entries}" ]]; then
    cp -a "${INSTALL_STAGING_DIR}/conf/." "${conf_dir}/"
    echo "已从镜像初始化默认配置: ${conf_dir}"
    return 0
  fi

  local staging_dir staged_config
  staging_dir="$(mktemp -d "${conf_dir}/.module-manager-sync.XXXXXX")"
  staged_config="${staging_dir}/module_manager.jsonc"
  if ! cp -a "${INSTALL_STAGING_DIR}/conf/module_manager.jsonc" "${staged_config}" \
    || ! mv -fT "${staged_config}" "${conf_dir}/module_manager.jsonc"; then
    rm -f "${staged_config}" 2>/dev/null || true
    rmdir "${staging_dir}" 2>/dev/null || true
    die "替换模块启动策略失败: ${conf_dir}/module_manager.jsonc"
  fi
  rmdir "${staging_dir}" 2>/dev/null || true
  echo "已从镜像同步模块启动策略并保留其他现场配置: ${conf_dir}/module_manager.jsonc"
}

cleanup_install() {
  local code="$1"
  cleanup_payload
  if [[ -n "${INSTALL_STAGING_DIR}" ]] && restore_previous_module_dir; then
    rm -rf -- "${INSTALL_STAGING_DIR}" || echo "警告: 清理安装暂存目录失败: ${INSTALL_STAGING_DIR}" >&2
  fi
  if [[ "${MSKDSP_MANAGED_UPDATE:-0}" == "1" && "${code}" -ne 0 ]]; then
    if [[ "${INSTALL_SWITCH_STARTED}" -eq 0 ]]; then
      exit "${MSKDSP_PREPARE_FAILURE_EXIT_V1}"
    fi
    if [[ "${code}" -eq "${MSKDSP_PREPARE_FAILURE_EXIT_V1}" ]]; then
      exit 1
    fi
  fi
}

ensure_log_dir() {
  local log_dir="${HOST_DIR}/log"
  if [[ -d "${log_dir}" ]]; then
    return 0
  fi
  mkdir -p "${log_dir}"
  echo "已创建日志目录: ${log_dir}"
}

prepare_host_network() {
  echo "镜像身份已验证，开始准备宿主机 networkd 策略兼容"
  # 构建时嵌入独立准备器，安装时无需依赖源码目录或运行业务镜像。
  if ! python3 -I -c "import base64, zlib; exec(compile(zlib.decompress(base64.b64decode('@@MSKDSP_NETWORKD_POLICY@@')), '<mskdsp-networkd-policy>', 'exec'))"; then
    die "宿主机网络准备失败，未替换既有业务容器"
  fi
}

extract_collector() {
  # gzip 的镜像 CRC 不覆盖扩展区。单独核实采集器，再允许加载镜像和执行宿主机准备。
  if ! python3 -I - "$0" "${PAYLOAD_TAR}" "$1" <<'PY'
import hashlib
import io
import sys
import zipfile
import zlib

limit = 1024 * 1024
marker = b"# MSKDSP_COLLECTOR_V1="
try:
    with open(sys.argv[1], "rb") as package:
        header, boundary, _ = package.read(limit).partition(b"\n__ARCHIVE_BELOW__\n")
    digests = [line[len(marker):] for line in header.splitlines() if line.startswith(marker)]
    if not boundary or len(digests) != 1:
        raise ValueError("采集程序校验标识缺失或重复")
    with open(sys.argv[2], "rb") as payload:
        fixed = payload.read(16)
        if len(fixed) != 16 or fixed[:4] != b"\x1f\x8b\x08\x04" or fixed[12:14] != b"MS":
            raise ValueError("采集程序扩展字段缺失")
        length = int.from_bytes(fixed[14:16], "little")
        if not length or int.from_bytes(fixed[10:12], "little") != length + 4:
            raise ValueError("采集程序扩展字段长度异常")
        data = payload.read(length)
    decoder = zlib.decompressobj()
    program = decoder.decompress(data, limit + 1)
    if (len(data) != length or not 0 < len(program) <= limit or not decoder.eof
            or decoder.unused_data or decoder.unconsumed_tail):
        raise ValueError("采集程序压缩数据不完整或超限")
    if hashlib.sha256(program).hexdigest().encode("ascii") != digests[0]:
        raise ValueError("采集程序摘要与安装包不符")
    with zipfile.ZipFile(io.BytesIO(program)) as archive:
        if archive.testzip() is not None:
            raise ValueError("采集程序归档校验失败")
    with open(sys.argv[3], "xb") as target:
        target.write(program)
except (OSError, ValueError, zlib.error, zipfile.BadZipFile) as error:
    sys.exit(f"纵密只读采集程序解包失败，{error}")
PY
  then
    die "纵密只读采集程序校验失败，未加载镜像或替换现有业务容器"
  fi
  echo "纵密只读采集程序摘要和归档校验通过"
}

start_container() {
  trap 'cleanup_install "$?"' EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM
  require_cmd docker
  require_cmd python3

  extract_payload
  parse_manifest "${PAYLOAD_TAR}"
  mkdir -p "${HOST_DIR}"
  INSTALL_STAGING_DIR="$(mktemp -d "${HOST_DIR}/.install-stage.XXXXXX")"
  local collector="${INSTALL_STAGING_DIR}/mskdsp-vertical-backup.pyz"
  extract_collector "${collector}"
  load_image_if_needed
  prepare_host_network
  cleanup_repo_tags
  stage_module_dir
  stage_default_conf
  ensure_log_dir
  # 旧容器仍运行时完成宿主机预检。
  if ! python3 -I "${collector}" preflight; then
    die "纵密采集预检失败，请检查管理员权限、Python 3.9、systemd 和固定目录，未替换既有容器"
  fi

  INSTALL_SWITCH_STARTED=1
  stop_container
  apply_runtime_files
  if [[ "${1:-}" == "--" ]]; then
    shift
  fi
  echo "运行容器固定使用 Asia/Shanghai（北京时间，UTC+8），并关闭 Docker 日志收集"
  echo "运行容器共享宿主机 /dev，支持访问真实串口与伪串口"
  local -a system_bus_mount=()
  local -a host_resolved_dns=()
  if [[ -S /run/dbus/system_bus_socket ]]; then
    system_bus_mount=(-v /run/dbus/system_bus_socket:/run/dbus/system_bus_socket:ro)
    echo "运行容器连接宿主机系统总线，支持逐接口 DNS 配置"
    if [[ -f /run/systemd/resolve/stub-resolv.conf ]]; then
      host_resolved_dns=(--dns 127.0.0.53)
      echo "运行容器使用宿主机 resolved 的共享环回 DNS"
    fi
  fi
  if ! docker run -d \
    --name "${CONTAINER_NAME}" \
    --privileged \
    --restart unless-stopped \
    --log-driver none \
    --network host \
    -v /dev:/dev \
    -v "${HOST_DIR}/conf:${CONTAINER_DIR}/conf" \
    -v "${HOST_DIR}/module:${CONTAINER_DIR}/module" \
    -v "${HOST_DIR}/log:${CONTAINER_DIR}/log" \
    "${system_bus_mount[@]}" \
    "${host_resolved_dns[@]}" \
    "$@" \
    "${LOCAL_IMAGE_ID}"; then
    die "运行 mskdsp 容器失败"
  fi
  local running
  running="$(docker inspect --format '{{.State.Running}}' "${CONTAINER_NAME}" 2>/dev/null || true)"
  if [[ "${running}" != "true" ]]; then
    die "mskdsp 容器未处于运行状态，请检查下位机服务日志"
  fi
  echo "mskdsp 容器已处于运行状态，镜像身份校验通过"
  if ! python3 -I "${collector}" install; then
    die "纵密只读采集服务安装失败，请检查宿主机环境及服务权限"
  fi
}

stop_container() {
  require_cmd docker
  local container_id state
  container_id="$(docker container ls --all --no-trunc --filter "name=^/${CONTAINER_NAME}$" --format '{{.ID}}')" \
    || die "无法查询业务容器，状态未知: ${CONTAINER_NAME}"
  if [[ -z "${container_id}" ]]; then
    return 0
  fi
  [[ "${container_id}" =~ ^[0-9a-f]{64}$ ]] || die "无法确认业务容器身份: ${CONTAINER_NAME}"

  echo "正在停止业务容器，等待应用退出最多 25 秒: ${CONTAINER_NAME}"
  if ! docker stop --time 25 "${container_id}" >/dev/null; then
    echo "警告: Docker 停止命令失败，继续确认业务容器状态: ${CONTAINER_NAME}" >&2
  fi
  state="$(docker inspect --format '{{.State.Status}} {{.State.Running}} {{.State.Pid}} {{.State.ExitCode}}' "${container_id}")" \
    || die "无法确认业务容器已退出: ${CONTAINER_NAME}"
  if [[ ! "${state}" =~ ^(exited|created)\ false\ 0\ [0-9]+$ ]]; then
    die "业务容器仍在运行或状态未知: ${CONTAINER_NAME} (${state})"
  fi
  if [[ "${state}" == "exited false 0 137" ]]; then
    echo "警告: 业务容器以 137 退出，可能因停止超时而收到 SIGKILL: ${CONTAINER_NAME}" >&2
  fi
  docker rm "${container_id}" >/dev/null || die "业务容器已退出，但移除失败: ${CONTAINER_NAME}"
  echo "业务容器已停止并移除: ${CONTAINER_NAME}"
}

main() {
  local cmd="${1:-}"
  if [[ -z "${cmd}" ]]; then
    usage
    exit 1
  fi
  shift || true
  case "${cmd}" in
    start)
      start_container "$@"
      ;;
    stop)
      stop_container
      ;;
    *)
      usage
      exit 1
      ;;
  esac
}

main "$@"
exit 0
__ARCHIVE_BELOW__
EOF

echo "以 gzip 级别 6 封装镜像载荷，不记录文件名和时间戳"
if ! python3 "${SCRIPT_DIR}/package_delta.py" "${INPUT_TAR}" "${OUTPUT_PATH}" "${SCRIPT_DIR}/network/networkd_policy.py"; then
  rm -f "${OUTPUT_PATH}"
  die "压缩镜像载荷失败，已清理不完整安装包"
fi
chmod +x "${OUTPUT_PATH}"

echo "已生成 gzip 自解压安装包: ${OUTPUT_PATH}"
