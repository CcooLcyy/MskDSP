"""为自解压安装包生成带压缩段长度索引的单成员 gzip。"""

from __future__ import annotations

import base64
import gzip
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
from typing import BinaryIO, Iterator
import zlib


MAX_ARCHIVE_BYTES = 4 * 1024 * 1024 * 1024
MAX_HEADER = 65536
MAX_SEGMENTS = 4096
MAX_SEGMENT = 16 * 1024 * 1024
MARKER = b"__ARCHIVE_BELOW__\n"
LARGE_FILE = 64 * 1024
READ_SIZE = 4 * 1024 * 1024
BLOCK = tarfile.BLOCKSIZE


def layer_boundaries(stream: BinaryIO, start: int, end: int) -> Iterator[int]:
    """在未压缩镜像层内分离大文件内容和易变的 tar 头，不提取或改写文件。"""
    offset = start
    while offset + BLOCK <= end:
        stream.seek(offset)
        header = stream.read(BLOCK)
        # 已压缩层或非 tar 数据保持原样，由外层按内容分段。
        if header[257:262] != b"ustar":
            return
        try:
            member = tarfile.TarInfo.frombuf(header, "utf-8", "surrogateescape")
        except tarfile.HeaderError:
            return
        data = offset + BLOCK
        if member.size < 0 or data + member.size > end:
            return
        if member.isfile() and member.size >= LARGE_FILE:
            yield data
            yield data + member.size
        offset = data + (member.size + BLOCK - 1) // BLOCK * BLOCK


def archive_boundaries(path: Path) -> Iterator[int]:
    """按镜像 tar 目录定位各层，避免新增、调序或大小变化移动后续层的切点。"""
    with tarfile.open(path, "r:") as archive, path.open("rb") as layer:
        for member in archive:
            if member.isfile() and member.size >= LARGE_FILE and not member.issparse():
                start = member.offset_data
                end = start + member.size
                yield start
                yield from layer_boundaries(layer, start, end)
                yield end


def pieces(path: Path, size: int) -> Iterator[memoryview]:
    with path.open("rb") as source:
        for end in archive_boundaries(path):
            yield from read_pieces(source, end)
        yield from read_pieces(source, size)


def read_pieces(source: BinaryIO, end: int) -> Iterator[memoryview]:
    while source.tell() < end:
        count = min(end - source.tell(), READ_SIZE)
        data = memoryview(source.read(count))
        if len(data) != count:
            raise ValueError("读取镜像 tar 时文件被截断")
        # 超大文件以 tar 块内容选取附加边界，平均每 2048 块命中一次。
        # CRC32 仅用于确定切点，复用前仍按压缩字节摘要匹配并校验整包。
        start = 0
        for pos in range(256 * 1024, count, BLOCK):
            if pos - start >= 256 * 1024 and zlib.crc32(data[pos - BLOCK:pos]) % 2048 == 0:
                yield data[start:pos]
                start = pos
        yield data[start:]


def compress(path: Path, size: int, payload: BinaryIO) -> list[int]:
    lengths = []
    start = 0
    with gzip.GzipFile(filename="", fileobj=payload, mode="wb", compresslevel=6, mtime=0) as archive:
        for piece in pieces(path, size):
            if archive.tell():
                # 同一 gzip 成员内刷新并清空字典，使下一段不依赖上段数据。
                archive.flush(zlib.Z_FULL_FLUSH)
                lengths.append(payload.tell() - start)
                start = payload.tell()
            archive.write(piece)
        if archive.tell() != size:
            raise ValueError("镜像 tar 分段后大小与原文件不符")
    # 首段含 gzip 文件头，末段需等关闭后计入 CRC 和原始长度。
    lengths.append(payload.tell() - start)
    return lengths


def indexed_header(header: bytes, lengths: list[int]) -> bytes:
    if not header.endswith(MARKER):
        raise ValueError("安装脚本头缺少载荷分界标记")
    if len(lengths) <= MAX_SEGMENTS and all(0 < size <= MAX_SEGMENT for size in lengths):
        index = b"# MSKDSP_DELTA_V1=" + b",".join(str(n).encode("ascii") for n in lengths) + b"\n"
        if len(header) + len(index) <= MAX_HEADER:
            print(f"已生成增量传输索引，共 {len(lengths)} 个压缩段")
            return header[:-len(MARKER)] + index + MARKER
    print(f"压缩段或脚本头超出增量索引限制，共 {len(lengths)} 段，保留全量安装包")
    return header


def package(source: Path, output: Path, helper: Path) -> None:
    helper_source = helper.read_bytes()
    compile(helper_source, str(helper), "exec")
    header = output.read_bytes()
    placeholder = b"@@MSKDSP_NETWORKD_POLICY@@"
    if header.count(placeholder) != 1:
        sys.exit("安装器宿主机准备器嵌入位置不唯一")
    header = header.replace(placeholder, base64.b64encode(helper_source))
    size = source.stat().st_size
    if size > MAX_ARCHIVE_BYTES:
        sys.exit(f"原始镜像 tar 大小超过 4 GiB 限制，不能发布: {size} 字节")
    # 在发布目录暂存压缩流，确定长度后写入脚本头，避免缓存整个镜像或二次压缩。
    with tempfile.TemporaryFile(dir=output.parent) as payload:
        lengths = compress(source, size, payload)
        header = indexed_header(header, lengths)
        print(f"镜像 tar 原始大小: {size} 字节，gzip 载荷大小: {payload.tell()} 字节")
        payload.seek(0)
        with output.open("wb") as package_file:
            package_file.write(header)
            shutil.copyfileobj(payload, package_file, length=1024 * 1024)


if __name__ == "__main__":
    package(*(Path(arg) for arg in sys.argv[1:]))
