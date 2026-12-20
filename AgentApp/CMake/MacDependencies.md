# macOS arm64 发布输入

[MacDependencies.json](MacDependencies.json) 固定来源、版本和部署文件的 SHA-256。先在独立目录准备依赖，再进行离线构建。路径可以含中文和空格。示例从主仓根目录执行，使用物理绝对路径。发布脚本不下载文件，不安装软件，也不改写输入目录。

| 输入 | 准备方式 | 默认位置 |
| --- | --- | --- |
| Qt 6.12.1 | 使用 Qt 在线仓库的 clang_64 双架构包，按清单的文件名模式取 qtbase、qttools、qtsvg、qttranslations 四份归档，分别核对同名的 `.sha256`。本次以 aqtinstall 3.3.0 安装。保留框架相对链接和 `bin/qt.conf` 的 `Prefix=..`。 | `build-tools/qt/6.12.1/macos` |
| CPython 3.12.16 | 核对 Astral 20261215 两份归档摘要。解开 `install_only_stripped` 的 `python/`，保留 `bin/python3 -> python3.12`。从 `pgo+lto-full` 的 `python/licenses/` 取下列许可证放入 `share/licenses/python-build-standalone/`。 | `build-tools/macos/python` |
| Node 24.22.3 | 从 Node 官方 Darwin arm64 归档提取 `bin/node` 和 `LICENSE`，保留可执行权限。清单记录解包后程序和这两个文件的合并摘要。 | `build-tools/macos/node` |
| REA 7.1.0 | 核对 npm 包的 SHA-512 integrity，将归档中 `package/` 的全部内容放入 `node_modules/rea-agents/`。保留捆绑依赖，不执行安装脚本。完整目录摘要与 [REA 安装脚本](../Tools/REA/install.py) 一致。 | `build-tools/macos/rea` |

Python 许可证文件名为 `LICENSE.<组件>.txt`。组件包括 `bzip2`、`cpython`、`expat`、`libedit`、`libffi`、`liblzma`、`libuuid`、`mpdecimal`、`ncurses`、`openssl-3`、`sqlite`、`tcl`、`zlib-ng`、`zlib`。

## 离线预检

```sh
root="$(pwd -P)/build-tools"
/usr/bin/python3 -I -B AgentApp/CMake/MacBundle.py --check-dependencies \
  --arch arm64 --qt "$root/qt/6.12.1/macos/bin/macdeployqt" \
  --python "$root/macos/python" --node "$root/macos/node" --rea "$root/macos/rea"
```

`tree_sha256` 按 [MacBundle.py](MacBundle.py) 的 `tree_digest` 计算。将入口排序，每层按名称排序深度优先遍历，每个普通文件依次写入相对路径的 UTF-8 字节、一个零字节、内容 SHA-256 的 32 字节原值，最后对整串计算 SHA-256。Qt 校验部署工具、配置、插件、翻译及全部 Qt 框架的 `Versions/A`。Python 校验解释器、标准库和许可证，排除 `site-packages`、`pkgconfig`、`__pycache__`、`*.pyc`、`*.a`。缺文件、额外部署文件、硬链接、未获许可的符号链接或摘要不符都会终止打包。

## 装配与核对

在单独的 Release 构建树指定 `BUILD_TESTING=OFF`、`CMAKE_OSX_ARCHITECTURES=arm64`、绝对路径 `CMAKE_PREFIX_PATH` 和 `FOUNDATION_BIN_DIR`，构建 `AgentAppBundle`。其他输入目录可用 `AGENTAPP_MAC_PYTHON_ROOT`、`AGENTAPP_MAC_NODE_ROOT`、`AGENTAPP_MAC_REA_ROOT` 和 `AGENTAPP_MAC_GUEST_ROOT` 设置。宿主的 [Codex Release 检查](../Tools/Codex/README.md) 与 [客体组装](../Tools/MacIsolation/assemble.py) 仍是前置步骤。测试构建树保留平铺布局。

| `AgentApp.app/Contents/` 内目录 | 交付内容 |
| --- | --- |
| `MacOS/` | AgentApp、AgentPlatformProbe、AgentIsolationHost、Logic/Module、Logic/View |
| `Frameworks/`、`PlugIns/` | Qt 框架、Foundation 动态库及 Qt 平台等插件，包含 `platforms/libqcocoa.dylib` |
| `Resources/` | codex-runtime、qt.conf、python/bin/python3 普通文件和标准库、node/bin/node、rea/node_modules/rea-agents、isolation 下原样保留的 Image、initramfs.gz 和已签名的 vfkit |

平铺构建的 `codex-runtime` 位于宿主同级。正式应用仅从 `Contents/Resources/codex-runtime` 读取。使用官方 `deploy.py --from-dir` 部署完整原包，保留 `codex` 的内嵌签名及 `manifest.json` 的原始字节。应用签名覆盖两份资源。发布前将整包移至含中文和空格的路径，复核签名、原包摘要、部署记录与宿主内嵌的清单摘要。

打包时用构建 `AgentIsolationHost` 的 `Guest.h` 核对三份隔离资源的 SHA-256，保留 vfkit 的虚拟化授权和原签名。Qt 框架与插件的动态库依赖必须来自系统或包内，拒绝指向包外的相对搜索路径。此流程使用本机临时签名，不提供 Developer ID 公证。

复制到新路径后，设置 `app` 为应用包的绝对路径。最后一条命令通过已嵌入的监督器和限制文件，在空工作区执行虚拟机探测，检查回执中的 `commandIsolation.available`、`toolchain.go`、`toolchain.cmake` 和 `toolchain.ctest`。

```sh
/usr/bin/codesign --verify --deep --strict "$app"
"$app/Contents/MacOS/AgentApp" --verify-codex-runtime
"$app/Contents/MacOS/AgentPlatformProbe" </dev/null
```

打包只取列明的产品目标和依赖，不复制测试宿主、用户数据、工作区或凭据。正式数据目录由 `QStandardPaths::AppLocalDataLocation` 决定。macOS 模型凭据使用当前用户私有的普通文件，权限为 `0600`。离线验证应用数据和凭据时使用独立测试宿主与隔离目录。
