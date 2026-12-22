# REA 7.1.0 的浏览器依赖与平台范围

**查项目文件时，可以先按已有资料选入口。** 两张本地 PNG、已保存的 Playwright 跟踪 ZIP 和 Electron 文件声明支持工作台预览。已有脚本清单、源码映射和两份本地记录的比对走 [Web 工程技能](WebEngineering.md)。只有原生模块字面量解析需要配套的隔离 Chromium。目录查询本身只读本地清单，不打开网页、不连接用户进程。

## 哪些操作依赖浏览器

按每项操作本身的直接要求统计。已有资料可能来自浏览器，但读取这些资料不必重放原会话。285 个 ID 中，270 项不直接依赖浏览器或脚本运行目标，1 项按需使用离线 Chromium，9 项依赖实际浏览器，3 项依赖 Electron 应用，2 项依赖 V8 运行目标。后面三类均未开放。无浏览器依赖的项目仍可能有独立的主机、工具链、材料或权限限制。

| 资料或环境 | 官方操作 | AgentApp 实际范围 |
| --- | --- | --- |
| 已有 PNG、Playwright ZIP、Electron 文件 | `compare_web_screenshots`、`inspect_playwright_trace`、`inspect_electron_fuses` | 直接预览像素统计、离线轨迹摘要和打包声明。没有截图、重放和启动应用权限 |
| 脚本、源映射、已保存记录 | `analyze_javascript_application`、`trace_web_source_location`、`compare_web_captures`、`compare_application_versions`、`compare_source_to_bundle`、`compare_javascript_export_shapes` | Web 工程技能处理项目内副本，使用 REA 的静态图或已有记录。无需访问原网页 |
| 本地脚本清单和按摘要核对的脚本文件 | `trace_web_module_imports` | Web 工程技能按 REA 的两种模式处理。无字面量导入时无需浏览器。有字面量时使用随包隔离的 Chromium 做标准模块解析。脚本执行情况仍为未知，计算式导入也不猜测 |
| 既有资料的其他处理 | `inspect_web_network_capture`、`reconcile_javascript_runtime`、`trace_application_feature`、`trace_javascript_semantics`、`compare_static_and_observed_endpoints` | 仅列目录。这些操作使用已有资料，涉及额外记录、敏感内容或尚未接入的输入约束 |
| 从已有记录导出 | `export_web_scripts`、`export_environment_bundle`、`recover_javascript_sources` | 仅列目录。需要写出资料或额外工具链，预览不提供这些权限 |
| 实际浏览器 | `list_browser_targets`、`inspect_web_page`、`analyze_web_bundle`、`observe_web_session`、`discover_webmcp_tools`、`capture_web_screenshot`、`capture_browser_scenario`、`observe_web_execution`、`inspect_web_event_listeners` | 仅列目录。即使分析结果是静态结构，`analyze_web_bundle` 的输入也依赖实际页面 |
| 实际 Electron 应用 | `list_electron_targets`、`inspect_electron_page`、`capture_electron_scenario` | 仅列目录，不连接或控制应用 |
| V8 运行目标 | `list_javascript_runtime_targets`、`observe_javascript_runtime` | 仅列目录，不连接运行时 |

浏览器组的 12 项中，9 项依赖真实浏览器，其余 3 项分别为截图对比、已有记录对比和既有网络记录读取。模块解析归于 application 组。仅看分组名无法得出依赖结论。

## Windows 目录口径

- `inventory` 默认在搜索、排序和分页之前过滤平台，返回 265 项。默认结果包括无法直接预览的索引，不能据此判断授权。
- `available:` 返回 64 项可预览的官方工具。`all:` 返回 285 项，包含 20 项平台不支持的记录。两个前缀之后均可加筛选词。分页使用同一查询和返回的 `next_offset`。
- 回执中 `official_tools` 和 `official_groups` 始终表示完整目录规模。`total` 是本次筛选结果数。`platform_hidden` 是模式因平台排除的条目数，完整目录及仅本地预览均为 0。
- `capabilities[id].channel` 表示预览、原生指南、工程技能或索引。`callable` 仅表示可通过当前 `rea_inspect` 调用，文件权限和实际输入仍需逐项核验。`host_supported` 为真只说明未遇到明示的宿主限制。部署缺失、工具链不匹配或材料不全时仍会拒绝。
- 工程技能中的 21 项按受控业务用途计。单独执行的技能需要配套安装和对应权限。技能内部打开、关闭和导入分析上下文等辅助动作不向用户独立开放，在表中归入索引。16 个内置视图另计。

| 官方组 | 总计 | 直接预览 | 会话指南 | 工程技能 | 仅索引 | 平台不支持 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| adb | 24 | 0 | 0 | 0 | 24 | 0 |
| android | 6 | 0 | 0 | 1 | 5 | 0 |
| apktool | 2 | 0 | 0 | 1 | 1 | 0 |
| application | 36 | 8 | 3 | 7 | 17 | 1 |
| artifact | 33 | 18 | 0 | 4 | 5 | 6 |
| browser | 12 | 1 | 0 | 1 | 10 | 0 |
| direct | 43 | 0 | 0 | 0 | 43 | 0 |
| electron | 6 | 1 | 0 | 1 | 4 | 0 |
| enhanced | 16 | 0 | 0 | 1 | 15 | 0 |
| firmware | 2 | 0 | 0 | 0 | 0 | 2 |
| flutter | 2 | 2 | 0 | 0 | 0 | 0 |
| frida | 9 | 0 | 0 | 0 | 9 | 0 |
| javascript-runtime | 2 | 0 | 0 | 0 | 2 | 0 |
| jeb | 4 | 0 | 0 | 0 | 4 | 0 |
| managed | 9 | 9 | 0 | 0 | 0 | 0 |
| native | 50 | 24 | 0 | 0 | 16 | 10 |
| pcap | 2 | 0 | 0 | 0 | 2 | 0 |
| session | 24 | 1 | 0 | 5 | 17 | 1 |
| uefi | 3 | 0 | 0 | 0 | 3 | 0 |
| **总计** | **285** | **64** | **3** | **21** | **177** | **20** |

## 平台边界

Windows 隐藏 7 项要求 macOS 的操作、8 项要求 Linux 的操作、4 项要求 Linux x64 的操作，以及 1 项要求 macOS 或 Linux 的操作。完整目录保留这些条目的限制说明。REA 只对一部分操作声明硬性宿主约束。未提供必要分析上下文的后续操作仍然只列目录，不视作可以执行。

`inspect_plist` 和 `inspect_asset_catalog` 依赖 macOS 系统工具。Windows 可用 [资产工程技能](StaticPlatforms.md) 读取已编译的界面资源。Mach-O 函数起点、Apple IPS、IPA 应用图等读取的是文件结构，继续保留。`inspect_native_dispatch_metadata` 可有符号来源，不能因为其中一种原生来源要求 macOS 就将整个操作隐藏。

## 清单来源与复核

以受控 REA 7.1.0 包内 `dist/mcp-catalog.json` 的名称和分组为全集。清单没有完整的宿主约束。锁定版本的 [生成脚本](../../Modules/ToolRunModule/rea_hosts.mjs) 核对目录摘要及 285 个合约 ID，从 `TOOL_CONTRACTS.availability.host`、提供器的结构化能力、会话策略及 REA 自身的宿主判断函数计算六个 Windows、macOS、Linux 与 x64、ARM64 组合。脚本只读取合约，不创建服务或探测设备。脚本没有接入应用运行时。

[ReaHosts.def](../../Modules/Shared/ReaHosts.def) 只存 24 条存在平台差异的限制。它不决定技能、授权、执行和安装状态。Qt 与工具通过同一个 [目录说明头](../../Modules/Shared/ReaCatalogLabels.h) 消费。升级锁定版时需核对目录摘要、特性接线和新平台组合。用已核验的配套 Node、REA 包及隔离目录复算，可在 AgentApp 源码目录用 PowerShell 7 执行下列核对。变量均使用经核验的绝对路径，`$scratch` 是单独创建的空目录。

```powershell
$source = (Resolve-Path 'Modules/ToolRunModule/rea_hosts.mjs').Path
$expected = (Resolve-Path 'Modules/Shared/ReaHosts.def').Path
$start = [Diagnostics.ProcessStartInfo]::new($node)
$start.WorkingDirectory = $package
$start.UseShellExecute = $false
$start.RedirectStandardOutput = $true
$start.Environment.Clear()
$start.Environment['SystemRoot'] = [Environment]::GetFolderPath('Windows')
foreach ($key in 'TEMP','TMP','TMPDIR','HOME','USERPROFILE') { $start.Environment[$key] = $scratch }
foreach ($arg in '--permission',"--allow-fs-read=$package",'--no-addons','--no-global-search-paths',
                   '--disallow-code-generation-from-strings','--input-type=module','--eval',
                   [IO.File]::ReadAllText($source)) {
    $start.ArgumentList.Add($arg)
}
$child = [Diagnostics.Process]::Start($start)
$generated = $child.StandardOutput.ReadToEnd().Replace("`r`n","`n")
$child.WaitForExit()
if ($child.ExitCode) { throw 'REA host declarations unavailable' }
[IO.File]::WriteAllText((Join-Path $scratch 'ReaHosts.def'), $generated)
if ($generated -cne [IO.File]::ReadAllText($expected).Replace("`r`n","`n")) { throw 'REA host declarations changed' }
```

复算只在隔离目录输出候选文件。若发现差异，先审阅官方来源和范围，更新生成文件与验收后再联编。

## 完整 ID 对照

下表按官方分组逐项归类。平台不支持项与普通索引分开计数。目录中的权限限制不因搜索或翻页而改变。

| 组 | Windows 范围 | 官方 ID |
| --- | --- | --- |
| adb | 仅索引 | `capture_adb_screen`、`collect_adb_bugreport`、`inspect_adb_client`、`inspect_adb_device`、`inspect_adb_display`、`inspect_adb_package`、`inspect_adb_window`、`install_adb_package`、`list_adb_devices`、`list_adb_directory`、`list_adb_features`、`list_adb_packages`、`list_adb_processes`、`list_adb_services`、`pull_adb_file`、`pull_adb_package`、`push_adb_file`、`read_adb_logcat`、`read_adb_setting`、`resolve_adb_packages`、`start_adb_activity`、`start_adb_app`、`stop_adb_app`、`uninstall_adb_package` |
| android | 技能 | `inspect_android_package` |
| android | 仅索引 | `inspect_android_class`、`inspect_android_jni_bindings`、`inspect_android_method`、`search_android_classes`、`trace_android_references` |
| apktool | 技能 | `inspect_apktool_client` |
| apktool | 仅索引 | `decode_android_resources` |
| application | 预览 | `inspect_analysis_settings`、`inspect_analysis_view`、`inspect_api_contract`、`inspect_evtx_archive`、`inspect_playwright_trace`、`project_android_application_graph`、`project_apple_application_graph`、`project_harmony_application_graph` |
| application | 指南 | `guided_workflows`、`read_guidance_section`、`search_guidance` |
| application | 技能 | `build_reconstruction_obligation_ledger`、`compare_application_versions`、`compare_javascript_export_shapes`、`compare_source_to_bundle`、`evaluate_reconstruction_coverage`、`trace_web_module_imports`、`trace_web_source_location` |
| application | 仅索引 | `act_on_build_computer`、`check_build_task`、`close_build_computer`、`compare_static_and_observed_endpoints`、`export_build_environment`、`export_environment_bundle`、`export_web_scripts`、`inspect_ntfs_journal`、`mark_build_checkpoint`、`measure_build_task`、`record_build_consent`、`start_build_capture`、`start_build_computer`、`stop_build_capture`、`trace_application_feature`、`trace_javascript_semantics`、`update_analysis_settings` |
| application | 平台不支持 | `recover_javascript_sources` |
| artifact | 预览 | `inspect_apk_signature`、`inspect_artifact`、`inspect_baml`、`inspect_deb_package`、`inspect_desktop_application`、`inspect_erlang_beam`、`inspect_go_binary`、`inspect_gpu_code_objects`、`inspect_il2cpp_metadata`、`inspect_labview_artifact`、`inspect_maven_gradle_metadata`、`inspect_model_artifact`、`inspect_nuget_nupkg`、`inspect_oci_image_layout`、`inspect_python_pyc`、`inspect_rust_binary`、`inspect_v8_code_cache`、`inspect_vsix_package` |
| artifact | 技能 | `compare_wasm_interfaces`、`decode_interface_builder`、`inspect_sqlite_database`、`inspect_wasm_artifact` |
| artifact | 仅索引 | `audit_release_exposure`、`extract_artifact`、`inspect_keyed_archive`、`inspect_yara_matches`、`trace_dylib_resolution` |
| artifact | 平台不支持 | `decode_signal_recording`、`inspect_asset_catalog`、`inspect_evm_interface`、`inspect_packet_capture`、`inspect_packet_fields`、`inspect_signal_decoders` |
| browser | 预览 | `compare_web_screenshots` |
| browser | 技能 | `compare_web_captures` |
| browser | 仅索引 | `analyze_web_bundle`、`capture_browser_scenario`、`capture_web_screenshot`、`discover_webmcp_tools`、`inspect_web_event_listeners`、`inspect_web_network_capture`、`inspect_web_page`、`list_browser_targets`、`observe_web_execution`、`observe_web_session` |
| direct | 仅索引 | `address_name`、`address_to_file_offset`、`annotate_native_function`、`comment`、`current_address`、`current_document`、`current_procedure`、`define_native_data_types`、`goto_address`、`inline_comment`、`inspect_native_data_type`、`inspect_native_instruction`、`inspect_native_load_image`、`list_bookmarks`、`list_documents`、`list_names`、`list_procedures`、`list_segments`、`list_strings`、`next_address`、`prev_address`、`procedure_address`、`procedure_assembly`、`procedure_callees`、`procedure_callers`、`procedure_info`、`procedure_pseudo_code`、`procedure_references`、`read_bytes`、`read_function_instructions`、`resolve_containing_procedure`、`resolve_native_call_targets`、`search_bytes`、`search_instructions`、`search_procedures`、`search_strings`、`set_address_name`、`set_addresses_names`、`set_bookmark`、`set_comment`、`set_inline_comment`、`unset_bookmark`、`xrefs` |
| electron | 预览 | `inspect_electron_fuses` |
| electron | 技能 | `analyze_javascript_application` |
| electron | 仅索引 | `capture_electron_scenario`、`inspect_electron_page`、`list_electron_targets`、`reconcile_javascript_runtime` |
| enhanced | 技能 | `analyze_function` |
| enhanced | 仅索引 | `analyze_swift_types`、`batch_decompile`、`binary_overview`、`decompile_all`、`find_xrefs_to_name`、`get_call_graph`、`get_objc_classes`、`get_objc_protocols`、`inspect_native_api`、`inspect_native_dispatch_metadata`、`inspect_procedure_hardware_instructions`、`trace_call_path`、`trace_feature`、`trace_native_ui_action`、`trace_native_values` |
| firmware | 平台不支持 | `extract_firmware`、`inspect_firmware_regions` |
| flutter | 预览 | `identify_flutter_build`、`inspect_dart_aot` |
| frida | 仅索引 | `close_frida_session`、`frida_session_status`、`instrument_with_frida`、`list_frida_devices`、`list_frida_processes`、`load_frida_script`、`resume_frida_session`、`start_frida_session`、`unload_frida_script` |
| javascript-runtime | 仅索引 | `list_javascript_runtime_targets`、`observe_javascript_runtime` |
| jeb | 仅索引 | `decompile_jeb_item`、`inspect_jeb_client`、`list_jeb_units`、`open_jeb_project` |
| managed | 预览 | `compare_managed_members`、`import_managed_reconstruction`、`inspect_managed_artifact`、`inspect_managed_members`、`inspect_managed_native_boundaries`、`inventory_managed_features`、`project_managed_application_graph`、`recover_protobuf_descriptors`、`verify_managed_native_boundaries` |
| native | 预览 | `identify_native_toolchain`、`inspect_apple_ips`、`inspect_binary_hardening`、`inspect_byte_entropy`、`inspect_devicetree`、`inspect_dwarf_units`、`inspect_elf_debug_link`、`inspect_elf_dependencies`、`inspect_elf_notes`、`inspect_elf_unwind_ranges`、`inspect_firmware_architecture_candidates`、`inspect_kernel_build_config`、`inspect_kernel_module`、`inspect_macho_function_starts`、`inspect_native_exports`、`inspect_native_initializers`、`inspect_pe_certificates`、`inspect_pe_imports`、`inspect_pe_load_config`、`inspect_pe_overlay`、`inspect_pe_resources`、`inspect_pe_unwind_ranges`、`inspect_uniffi_library`、`inspect_windows_shortcut` |
| native | 仅索引 | `capture_native_ui_scenario`、`close_gdb_session`、`close_rizin_debug_session`、`cutter_command`、`execute_rizin_command`、`gdb_console`、`gdb_session_status`、`inspect_esp_nvs`、`inspect_firmware_mmio`、`inspect_firmware_vector_table`、`inspect_with_objdump`、`list_cutter_sessions`、`observe_native_ui`、`rizin_debug_command`、`rizin_debug_session_status`、`sample_windows_process` |
| native | 平台不支持 | `demangle_swift`、`inspect_binary_layout`、`inspect_macho`、`inspect_plist`、`inspect_recorded_crash`、`inspect_signature`、`list_architectures`、`observe_native_calls`、`start_gdb_session`、`start_rizin_debug_session` |
| pcap | 仅索引 | `inspect_pcap_capture`、`inspect_pcap_client` |
| session | 预览 | `compare_artifacts` |
| session | 技能 | `compare_bundles`、`get_evidence_bundle`、`list_unknowns`、`verify_reconstruction`、`verify_unknown_resolution` |
| session | 仅索引 | `binary_session`、`build_call_path`、`close_binary`、`compare_functions`、`compare_process_captures`、`correlate_static_and_runtime`、`export_evidence_bundle`、`find_changed_behavior`、`get_navigation_context`、`import_evidence_bundle`、`inspect_address_context`、`match_native_functions`、`open_binary`、`open_bundle_resources`、`record_unknown`、`reset_investigation`、`update_unknown` |
| session | 平台不支持 | `capture_process_scenario` |
| uefi | 仅索引 | `extract_uefi_firmware`、`inspect_uefi_firmware`、`inspect_uefi_nvram` |
