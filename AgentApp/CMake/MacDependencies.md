# macOS arm64 发布输入

[MacDependencies.json](MacDependencies.json) 固定来源、版本和部署文件的 SHA-256。先在独立目录准备依赖，再进行离线构建。路径可以含中文和空格。示例从主仓根目录执行，使用物理绝对路径。发布脚本不下载文件，不安装软件，也不改写输入目录。

| 输入 | 准备方式 | 默认位置 |
| --- | --- | --- |
| Qt 6.12.1 | 使用 Qt 在线仓库的 clang_64 双架构包，按清单的文件名模式取 qtbase、qttools、qtsvg、qttranslations 四份归档，分别核对同名的 `.sha256`。本次以 aqtinstall 3.3.0 安装。保留框架相对链接和 `bin/qt.conf` 的 `Prefix=..`。 | `build-tools/qt/6.12.1/macos` |
| Node 24.22.3 | 从 Node 官方 Darwin arm64 归档提取 `bin/node` 和 `LICENSE`，保留可执行权限。清单记录解包后程序和这两个文件的合并摘要。 | `build-tools/macos/node` |
| REA 7.1.0 | 核对 npm 包的 SHA-512 integrity，将归档中 `package/` 的全部内容放入 `node_modules/rea-agents/`。保留捆绑依赖，不执行安装脚本。完整目录摘要与 [REA 安装脚本](../Tools/REA/install.py) 一致。 | `build-tools/macos/rea` |

构建和验收脚本使用受控的 Python 解释器，应用包内不再部署 Python 运行时。

## 离线预检

```sh
root="$(pwd -P)/build-tools"
/usr/bin/python3 -I -B AgentApp/CMake/MacBundle.py --check-dependencies \
  --arch arm64 --qt "$root/qt/6.12.1/macos/bin/macdeployqt" \
  --node "$root/macos/node" --rea "$root/macos/rea"
```

`tree_sha256` 按 [MacBundle.py](MacBundle.py) 的 `tree_digest` 计算。将入口排序，每层按名称排序深度优先遍历，每个普通文件依次写入相对路径的 UTF-8 字节、一个零字节、内容 SHA-256 的 32 字节原值，最后对整串计算 SHA-256。Qt 校验部署工具、配置、插件、翻译及全部 Qt 框架的 `Versions/A`。缺文件、额外部署文件、硬链接、未获许可的符号链接或摘要不符都会终止打包。

## 装配与核对

在单独的 Release 构建树指定 `BUILD_TESTING=OFF`、`CMAKE_OSX_ARCHITECTURES=arm64`、绝对路径 `CMAKE_PREFIX_PATH` 和 `FOUNDATION_BIN_DIR`，构建 `AgentAppBundle`。其他输入目录可用 `AGENTAPP_MAC_NODE_ROOT` 和 `AGENTAPP_MAC_REA_ROOT` 设置。构建宿主时仍须完成 [Codex Release 检查](../Tools/Codex/README.md)。测试构建树保留平铺布局。

| `AgentApp.app/Contents/` 内目录 | 交付内容 |
| --- | --- |
| `MacOS/` | AgentApp、Logic/Module 下的 ProjectModule、CodexAdapterModule、SessionModule、ToolRunModule 和 Logic/View 下的 SessionUI |
| `Frameworks/`、`PlugIns/` | Qt 框架、Foundation 动态库及 Qt 平台等插件，包含 `platforms/libqcocoa.dylib` |
| `Resources/` | codex-runtime、qt.conf、node/bin/node、rea/node_modules/rea-agents |

平铺构建的 `codex-runtime` 位于宿主同级。正式应用仅从 `Contents/Resources/codex-runtime` 读取。使用官方 `deploy.py --from-dir` 部署完整原包，保留 `codex` 的内嵌签名及 `manifest.json` 的原始字节。应用签名覆盖两份资源。发布前将整包移至含中文和空格的路径，复核签名、原包摘要、部署记录与宿主内嵌的清单摘要。

Qt 框架与插件的动态库依赖必须来自系统或包内，拒绝指向包外的相对搜索路径。此流程使用本机临时签名，不提供 Developer ID 公证。

复制到新路径后，设置 `app` 为应用包的绝对路径。依次验证应用签名和随包内核。

```sh
/usr/bin/codesign --verify --deep --strict "$app"
"$app/Contents/MacOS/AgentApp" --verify-codex-runtime
```

打包只取列明的产品目标和依赖，不复制测试宿主、用户数据、工作区或凭据。正式数据目录由 `QStandardPaths::AppLocalDataLocation` 决定。macOS 模型凭据使用当前用户私有的普通文件，权限为 `0600`。离线验证应用数据和凭据时使用独立测试宿主与隔离目录。
