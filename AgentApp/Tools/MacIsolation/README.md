# macOS 离线构建客体

当前锁定 Apple Silicon、macOS 26 和可用的硬件虚拟化。客体由 [vfkit v0.6.4](https://github.com/crc-org/vfkit/releases/tag/v0.6.4) 启动，用 [Kata 3.17.0](https://github.com/kata-containers/kata-containers/releases/tag/3.17.0) 的 arm64 内核、Debian trixie arm64 和 Linux Go 工具链。固定 URL、字节数、SHA-256 和 Debian 包顺序见 [guest.lock.json](guest.lock.json)。

## 显式制备

在仓库根目录执行。首次联网准备时，以下命令只下载缺失的锁定归档。已有完整缓存时去掉 `--download` 即可离线重建。缓存和输出使用不同的绝对路径，禁止链接。发现已有文件与摘要不符时会停止，保留现场。

```sh
/usr/bin/python3 -I -B AgentApp/Tools/MacIsolation/prepare.py \
  --cache "$PWD/build-tools/guest-cache" \
  --output "$PWD/build-tools/macos" --download
```

缓存下的 `guest-deps/` 保存 vfkit 和 Kata 归档，`guest-root/` 保存 Go 归档，`guest-root/debs/` 保存各包。制备程序直接读取包内数据，按序写入 GNU tar，保留 Linux 大小写和权限，清除 set-id 位。整个过程不运行安装脚本。输出为 `guest-deps/vfkit`、`guest-deps/vmlinux-arm64`、`guest-root/rootfs.tar`。根归档应有 32110 个成员、744857600 字节，摘要以清单为准。需要复验时指定新的空输出目录。

## 构建与探测

AgentApp 的 macOS CMake 目标默认读取上述输出。其他受控构建目录通过 `-DAGENTAPP_MAC_GUEST_ROOT=<绝对目录>` 指定。构建 `AgentIsolationHost` 会复核三项摘要和 vfkit 签名，并把监督器和限制文件装入 initramfs。CMake 和正式运行期均不下载依赖。保留 vfkit 原签名。

在测试构建的可执行目录或正式包的 `Contents/MacOS` 内执行 `./AgentIsolationHost --probe </dev/null`。退出码为零且 JSON 中 `isolation` 为真才表示隔离探测成功。命令执行仍会重新校验运行包、监督器帧、临时区租约和工单身份。客体仅挂载单次调用的交换目录。

受管探测和执行都按顺序写入监督器与限制文件两帧，每帧由十进制字节数、换行和原始字节组成。写满两帧后保持标准输入打开，取消时关闭，宿主会回收整台客体。需授权的执行先等 `AGENTAPP_READY` 行，确认允许后再发送单字节 `G`。探测和导出无需授权字节。

归档与生成物保留在忽略目录。对外分发前需核对各组件许可并按要求提供对应源码，Debian 许可位于客体的 `/usr/share/doc` 和 `/usr/share/common-licenses`，Go 许可位于 `/usr/local/go/LICENSE`。
