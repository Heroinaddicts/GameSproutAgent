# 给 AgentApp 部署 GameSproutCodex

使用 Python 3.9 以上版本的标准库。从主仓根目录运行。示例中的 `runtime/stage/AgentApp.exe` 请替换为实际的 AgentApp 可执行文件路径。Linux 和 macOS 使用对应的无扩展名可执行文件，macOS 应指向应用包内的 `Contents/MacOS/AgentApp`。

## 获取主仓指定的版本

`codex_source` 指向私有仓库 [GameSproutCodex](https://github.com/Heroinaddicts/GameSproutCodex)。开发机和构建机都需要该仓库的读取权限。已有检出先确认子模块内的修改已妥善保存。更新主仓后执行以下命令，让本地子模块使用新的远端并检出主仓锁定的提交。

```sh
git submodule sync -- codex_source
git submodule update --init -- codex_source
git submodule status -- codex_source
```

日常构建按主仓登记的提交取源码。合并 OpenAI 更新、处理冲突和回退的步骤见 [GameSproutCodex 维护指南](../../../codex_source/GAMESPROUT.md)。更新源码后还需重新部署配套程序。

## 从锁定源码构建并部署

```sh
python -I -B AgentApp/Tools/Codex/deploy.py --app runtime/stage/AgentApp.exe --build runtime/codex-target
```

`--build` 指定独立的 Cargo 产物目录。先准备好 Git、Rust 工具链、平台构建依赖和主仓登记的 `codex_source` 子模块。脚本在构建前后核对该子模块的 HEAD 与主仓 HEAD 登记的 Git SHA，并拒绝本地改动。脚本不会更新子模块。

脚本在 `codex_source/codex-rs` 中读取 `cargo metadata --locked --no-deps`，按实际包名调用 `cargo build --locked`，从 Cargo 返回的可执行文件路径复制产物。默认使用 `release`，可用 `--profile dev` 等切换配置。锁定构建仍可能下载本地未缓存的依赖。

## 只部署预编译产物

将 `--from-dir` 指向直接包含可执行文件的可信目录。用本次构建提供的 40 位来源提交号替换示例中的占位符。该模式不运行 Git、Cargo 或待部署程序。

```sh
python -I -B AgentApp/Tools/Codex/deploy.py --app runtime/stage/AgentApp.exe --from-dir runtime/codex-target/release --source-sha "完整来源SHA"
```

Windows 构建、部署和校验固定使用以下五个程序，忽略预编译目录中残留的旧服务和其他文件。

- `codex.exe`
- `codex-code-mode-host.exe`
- `codex-exec-server.exe`
- `codex-command-runner.exe`
- `codex-windows-sandbox-setup.exe`

其他平台仅复制 `codex`，请保留可执行权限。

## 离线校验

在主仓中运行以下命令，直接对照当前提交锁定的子模块版本。未检出主仓的打包环境可用第二条命令指定预期提交号。

```sh
python -I -B AgentApp/Tools/Codex/deploy.py --app runtime/stage/AgentApp.exe --verify
python -I -B AgentApp/Tools/Codex/deploy.py --app runtime/stage/AgentApp.exe --verify --source-sha "完整来源SHA"
```

显式提供预期 SHA 时无需 Git 或源码。省略 `--source-sha` 时，校验使用主仓 HEAD 中的子模块提交号。脚本核对应用同级的 `codex-runtime/manifest.json` 中的 `source_sha`、文件清单和每个文件的 SHA-256，成功返回 0。预编译产物的来源由构建方声明，摘要用于检测文件变化，无法单凭二进制反推出来源提交。

部署先在应用同级暂存并核验新文件。已有目录必须通过原清单校验才能更新。若发现无清单、缺件、摘要不符或无关文件，脚本会停止并保留原目录。请在应用停止使用这些文件时更新，勿将二进制或运行目录提交到版本库。

AgentApp 优先使用显式指定的 `AGENTAPP_CODEX_EXE`，随后查找应用程序目录下的 `codex-runtime/codex.exe` 或 `codex-runtime/codex`。只有缺少整个配套目录的开发环境才回退到系统查找。验证配套版本时，请确保启动进程没有设置该覆盖变量。
