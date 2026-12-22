# Windows 本地平台资料检查

资产技能的 `platforms.py` 适用于已获授权的项目副本。在项目根下用受控 Python 运行，脚本从已部署的 AgentApp 目录加载。先将 `$app`、`$python` 分别设为安装的 AgentApp.exe 和 Python 的绝对路径。

```powershell
$platforms = Join-Path (Split-Path -Parent $app) 'AgentSkills/asset-engineering/scripts/platforms.py'
& $python -I -B -S $platforms probe
& $python -I -B -S $platforms apktool
& $python -I -B -S $platforms android 'Assets/sample.apk'
& $python -I -B -S $platforms interface 'Assets/Sample.app'
& $python -I -B -S $platforms sqlite 'Data/catalog.sqlite3'
```

| 子命令 | REA 7.1 调用 | 返回内容和限制 |
| --- | --- | --- |
| probe | inspect_apktool_client | 核对部署的 REA、Windows 后端和两个 JAR，实际读取 Apktool 版本。supported 列出接入范围，具体文件仍需逐项检查 |
| apktool | inspect_apktool_client | 仅核对已安装的 Apktool 3.0.3 版本，不接受输入文件 |
| android | inspect_android_package | 查看 APK 的类、资源、权限和组件声明计数。使用 REA 的摘要视图，核对来源、文件和后端摘要。未做签名验证，不推断运行行为 |
| interface | open_bundle_resources、decode_interface_builder | 从 .app 目录的 Info.plist 和编译好的 .nib 资源统计文档、对象、连接及层次完整的文档数量。支持 .storyboardc 下的编译资源，空结果不能确认成功 |
| sqlite | inspect_sqlite_database | 只统计表、索引、视图、触发器数量。使用 schema_scope=inventory，不查询数据行，不输出表名或 SQL。输入须为已关闭且无伴随日志的 .db、.sqlite 或 .sqlite3 独立导出 |
| plist、assets | inspect_plist、inspect_asset_catalog | 两项分别要求 macOS 的 plutil、assetutil。在本版 Windows 环境明确报告不可用 |

## 范围与判读

- 每次只指定项目内一个相对路径。输入上限为 32 MiB，应用包按所选资源总量计，最多检查 4096 个目录项、16 层。拒绝链接、绝对路径、上级目录及敏感文件名。
- 宿主先生成独立临时快照，REA 只能收到所选快照及固定操作。应用包保留资源布局，不复制应用程序。返回 JSON 只包含状态、计数或固定版本，原始记录和路径不进入输出。退出时移除快照。
- Windows 下 REA 的子进程管理要求配套 x64 Node。SQLite 核验此版本的固定摘要后启动独立工作进程。Android 使用受控 JDK 25、JADX headless MCP 0.8.0 和配套 x64 Node，JAR 来自安装目录里的 EngineeringTools。不会从项目、系统 PATH 或外部环境变量选择替代程序。
- 退出码 0 表示取得对应静态结果，1 表示文件或证据无法核实，2 表示输入范围、平台或安装条件不满足。请按返回原因核对文件或重新部署配套工具。
