---
name: web-engineering
description: 对授权项目中的 JavaScript、TypeScript、WebAssembly、Python 或 Java 源文件做静态检查，或用 Android SDK 编译单个资源与 Java 源文件。适合核对交付前的语法、类型和编译质量。
---

# Web 与跨平台单文件检查

仅处理用户授权的普通工程文件。保持 Codex 当前工作目录为项目根，沿用原生沙箱和审批。脚本路径从本技能的实际安装位置取得，不使用项目里的同名脚本、PATH、包管理器或下载工具。不得读取密钥、凭据或其他未授权资料，不运行项目代码、安装钩子、Gradle 脚本、设备工具或编译产物。

使用受控的 Python 3.11+ 绝对路径，以隔离模式运行 [web.py](scripts/web.py)。以下 PowerShell 示例中，$python 为该解释器，$check 为本技能 scripts/web.py 的绝对路径。先运行探测，按任务只选需要的命令。

~~~powershell
& $python -I -B -S $check probe
& $python -I -B -S $check js "src/view.mjs"
& $python -I -B -S $check ts "src/model.ts"
& $python -I -B -S $check wasm "dist/math.wasm"
& $python -I -B -S $check wasm "src/math.wat"
& $python -I -B -S $check python "tools/prepare.py"
& $python -I -B -S $check java "src/Card.java"
& $python -I -B -S $check android-java "src/Label.java"
& $python -I -B -S $check android-res "app/src/main/res/values/strings.xml"
~~~

- Node 检查 JS 语法，.mjs 为模块，.js 与 .cjs 为 CommonJS。WABT 的 wasm-validate 校验二进制模块，.wat 先由 wat2wasm 在临时目录编译。禁止实例化或运行模块。
- TypeScript 使用本机编译器 API、严格模式及标准库，不加载项目配置、依赖、插件。导入缺失可能源于单文件隔离。Python 只编译语法，不导入源码。
- Java 使用 javac，禁用注解处理器。Android Java 使用本机 SDK 的 android.jar，资源用 AAPT2 编译单个 values 或布局 XML 等资源。输出仅在独立临时目录中验证并清理。单文件通过不能证明 APK、完整应用或跨文件依赖可构建。

只接受项目相对路径，单文件上限 16 MiB。探测只说明工具位置。报告实际检查的文件、工具、结果和首个有效诊断。退出码 0 表示所选检查通过，1 表示输入未通过，2 表示缺少依赖、输入范围不符或检查无法完成。缺工具时说明缺口，不切换执行权限。
