#!/usr/bin/env bash
# Windows 入口负责 WSL 管理和下载。本脚本在相应工作区的 WSL 挂载点运行。
set -eu -o pipefail
project=$(pwd -P)
terminal=/root/.local/share/strata/terminal/0.1.72
cli=/root/.local/bin/strata
engine=/root/.local/share/strata/components/engine/0.1.72-linux-aarch64-cuda-cuda13
feed="$project/runtime/strata/feed"
data="$project/Models/Strata"
model=Qwen3.8-Flash-Next-Q4_K_M
main="$project/Models/$model/$model-00001-of-00004.gguf"
pack="$data/packs/unsloth-custom-qwen-q4-local"
draft="$data/dflash2/qwen3.8-flash-next-dflash2.q4_0-selq4.pack"
draft_hash=4a42b98220ea7880664002c8edda1563aecbae754b762a2e2f31b2b91ee93ecd

fail() { printf '%s\n' "$*" >&2; exit 1; }
terminal_ready() {
    [[ -x "$cli" && -x "$terminal/python/bin/python3.12" &&
       "$(readlink -f "$cli")" == "$terminal/bin/strata" &&
       "$(cat "$terminal/VERSION")" == 0.1.72 ]]
}
engine_ready() {
    [[ -x "$engine/strata" && -s "$engine/engine-component.json" ]]
}
check_pack() {
    # 指纹来自同一套四分片和 0.1.72 工具。对比索引及完整的 tokenizer，
    # 同时覆盖原始 shard 1 的偏移、shard 2/3 以及跨 shard 3/4 的专家映射。
    (cd "$1" && sha256sum -c - <<'HASHES'
3c267fa09293b0c7eec483e70529ea82f5a4a0de6cfadf09f7e13bceb5dc7c0e  dense.bin
3a5ce96ea0c4e8494cd6bc34e2ef4cfecd4350632115e8fa2923c25da1218c24  index.txt
660563779a6369f86760e4b283b51e040763a537933900da8d4a37c40f237b72  native_experts.txt
c3cf9e34abf4f9e36c2d72165aa9c132d3e2a725b6c2586aaa3a8af9d7a81041  tokenizer/chat_template.jinja
4ba698529766c7a2f5052083ea10cdf2485577f5237a332ee291054eb11e3332  tokenizer/merges.txt
5088c8c298fc06af8382ddb3b76c888703ac2634e82263b97eedcc2ad202738b  tokenizer/token_type.json
1b2c88fae5c21ddbc12cc0575112df096cb8a8ae6e70fa8d3a9dce5edc575760  tokenizer/tokenizer.json
4ba64f0332abcfb0b600b7df1537d1e836e68009d5fb7cdb77339738dc6365c4  tokenizer/vocab.json
HASHES
    )
}

tmp_pack=''
partial=''
cleanup() {
    # 只清理本次 mktemp 返回的绝对路径。若目录改为链接，保留现场。
    if [[ -n "$tmp_pack" && -d "$tmp_pack" && ! -L "$tmp_pack" &&
          "$(realpath -e -- "$tmp_pack")" == "$project/Models/Strata/packs/.preparing-q4."???????? ]]; then
        rm -rf --one-file-system -- "$tmp_pack"
    fi
    if [[ -n "$partial" && -f "$partial" && ! -L "$partial" &&
          "$(realpath -e -- "$partial")" == "$project/Models/Strata/dflash2/.preparing-dflash2."???????? ]]; then
        rm -f -- "$partial"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

case "${1:-}" in
preflight)
    source /etc/os-release
    [[ "$ID:$VERSION_ID:$(uname -m)" == ubuntu:24.04:aarch64 ]] ||
        fail '需要 ARM64 架构的 Ubuntu 24.04。'
    [[ -e /dev/dxg ]] || fail '未检测到 WSL GPU 设备 /dev/dxg，请检查 Windows NVIDIA 驱动和 WSL 2。'
    [[ "$(cat /proc/1/comm)" == systemd ]] ||
        fail '当前发行版需要 systemd。在 /etc/wsl.conf 的 [boot] 下设置 systemd=true，然后在服务空闲时重新启动该发行版。'
    for tool in bash curl sha256sum tar systemd-run flock python3; do
        command -v "$tool" >/dev/null || fail "Ubuntu 内缺少命令：$tool"
    done
    echo 'WSL 前置检查通过。'
    exit 0 ;;
runtime-ready) terminal_ready && engine_ready; exit $? ;;
verify|install) ;;
*) fail '请通过 deps/install-strata.ps1 调用。' ;;
esac

if [[ "$1" == install ]]; then
    if ! terminal_ready; then
        if [[ -e "$cli" || -L "$cli" || -e "$terminal" ]]; then
            fail "发现其他版本或不完整的 Strata，保留现有安装。请检查 $cli 和 $terminal。"
        fi
        echo '从校验通过的本地发行包安装 Strata Terminal，使用上游内置密钥验证更新源。'
        # install.sh 的 curl 和签名校验器均需要能拼接相对资产名的地址。
        # 父进程拥有监听 socket；安装成功、中断或失败都会关闭它。
        python3 - "$feed" <<'PY'
import functools
import os
import subprocess
import sys
import threading
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

feed = Path(sys.argv[1])
handler = functools.partial(SimpleHTTPRequestHandler, directory=str(feed))
with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    env = os.environ.copy()
    env.update(STRATA_FEED=f"http://127.0.0.1:{server.server_port}",
               no_proxy="127.0.0.1,localhost", NO_PROXY="127.0.0.1,localhost")
    try:
        subprocess.run(["sh", str(feed / "install.sh")], env=env, check=True)
    finally:
        server.shutdown()
        thread.join()
PY
    fi
    if ! engine_ready; then
        echo '从本地签名更新源安装 ARM64 CUDA 引擎。'
        "$cli" update --feed "$feed" --no-control --backend cuda --yes
    fi
fi
terminal_ready && engine_ready || fail '缺少匹配的 Strata Terminal 或 CUDA 引擎。'
py="$terminal/python/bin/python3.12"
echo '检查 0.1.72 CUDA 引擎清单及清单中的文件。'
(cd "$engine" && echo 'ef0bf1d531c8c1c62889cf22337655351b29a2abe5f34b33a04dd9111a7d91be  engine-component.json' | sha256sum -c -
 "$py" -c 'import json; print("\n".join("{sha256}  {path}".format_map(f) for f in json.load(open("engine-component.json"))["files"]))' | sha256sum -c -)

if [[ "$1" == install && ! -e "$pack" ]]; then
    echo '读取现有 GGUF 并建立模型索引、dense.bin 和 tokenizer，专家继续映射到原分片。'
    mkdir -p "$data/packs"
    tmp_pack=$(mktemp -d "$data/packs/.preparing-q4.XXXXXXXX")
    "$py" "$terminal/tools/iq_pack.py" --gguf "$main" --out "$tmp_pack" --compat-bf16
    check_pack "$tmp_pack"
    mv -T -- "$tmp_pack" "$pack"
    tmp_pack=''
else
    check_pack "$pack" || fail "模型 pack 缺失或内容异常，请核对 $pack。"
fi
if [[ "$1" == install && ! -e "$draft" ]]; then
    echo '将已校验的 DFlash2 原始权重转换为 Q4_0 草稿包。'
    mkdir -p "$data/dflash2"
    partial=$(mktemp "$data/dflash2/.preparing-dflash2.XXXXXXXX")
    "$py" "$terminal/tools/dflash2_pack.py" "$data/draft-source/model.safetensors" \
        "$data/draft-source/config.json" "$partial" --q4_0 --q4_0-selector
    printf '%s  %s\n' "$draft_hash" "$partial" | sha256sum -c -
    mv -T -- "$partial" "$draft"
    partial=''
else
    printf '%s  %s\n' "$draft_hash" "$draft" | sha256sum -c -
fi
echo 'Strata 运行时、Q4 辅助文件和 DFlash2 校验完成。'
