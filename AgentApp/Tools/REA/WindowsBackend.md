# Windows 本地工程后端

使用 [windows_backend.py](windows_backend.py) 单独安装配套工具。默认目录为仓库根下的 `runtime/rea-windows`，可用 `--root` 指定隔离的绝对目录。与 `runtime/rea` 分开。Windows ARM64 与 x64 均使用官方 x64 后端，须传入目标宿主的 `--arch`。安装和校验只读取分发包或文件字节，不启动 Node、Java、Ghidra 或待检查程序。

## 离线安装

准备 Windows 上受控的 Python 3.11 或更高版本，使用绝对路径运行。在仓库根目录打开 PowerShell，把以下示例中的解释器和缓存目录替换为实际路径。缓存应位于 `runtime` 之外，并包含表中的三个原始文件。

| 分发内容 | 缓存文件名 | 安装后的位置 |
| --- | --- | --- |
| Node.js 24.22.3 Windows x64 | `node.exe` | `node.exe` |
| Eclipse Temurin JDK 25.0.5.1+2 Windows x64 | `OpenJDK25U-jdk_x64_windows_hotspot_25.0.5.1_2.zip` | `jdk/` |
| Ghidra 12.2 PUBLIC | `ghidra_12.2_PUBLIC_20261016.zip` | `ghidra/` |

```powershell
$python = 'C:/Program Files/Python315/python.exe'
$packages = (Join-Path $PWD 'build-tools/rea-windows')
$arch = 'arm64'
$installer = 'AgentApp/Tools/REA/windows_backend.py'
& $python -I -B -S $installer --arch $arch --packages $packages --check-packages
& $python -I -B -S $installer --arch $arch --packages $packages --install
& $python -I -B -S $installer --arch $arch --verify
```

安装器固定三个官方下载地址及 SHA-256。仅显式运行以下命令时才会联网获取缓存中缺失的文件。已有文件校验失败会报错并保留原件。此命令本身不会安装。

```powershell
& $python -I -B -S $installer --arch $arch --packages $packages --fetch
```

两个 ZIP 只去掉最外层版本目录。包内子目录、空目录和许可证全部保留，包括 `jdk/legal/` 和 `ghidra/LICENSE`。Node 使用官方单文件分发。也可用 `--from-runtime <绝对目录>` 代替 `--packages`，导入经过核验的整个后端。安装器在目标同卷的临时目录准备，核验完整后一次重命名发布。已有安装仅校验复用，异常不覆盖。再次检查时使用 `--verify`，需要同时核对三份原包可再传 `--packages`。

## 运行前校验

安装器与技能共用 [backend.py](../Skills/dotnet-engineering/scripts/backend.py) 的 `verify(root)`。传入后端目录的绝对路径，校验失败抛出 `ValueError`。应停止本次使用并核对来源，不能改用 PATH 中的程序。禁止向此目录写入项目、日志或临时文件。

信任依据是技能包内固定的 `TREE_SHA256`。该值从核实过的官方原件按上述布局计算，覆盖 5,756 个文件和 1,585 个子目录。按区分大小写的 UTF-8 相对路径字节排序，路径分隔符用 `/`。目录记录为 `D`、路径和一个零字节，文件记录为 `F`、路径、一个零字节及文件 SHA-256 的 32 个原始字节。将记录依次送入 SHA-256。链接、重解析点、非独立普通文件及任何内容或名册差异均会导致校验失败。更新工具时需从新核实的官方原件重新计算，随源码审查并重新打包技能。
