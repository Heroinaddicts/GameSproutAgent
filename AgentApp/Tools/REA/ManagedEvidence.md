# 用 REA 核对托管工程的重建证据

在 Windows 上使用已部署的 [evidence.py](../Skills/dotnet-engineering/scripts/evidence.py)。只检查当前项目中获准静态处理的普通程序集和明确选定的 JSON 资料。需要配套的 Node 和 REA 7.1。脚本不会加载待检程序集、运行工程代码、调用构建脚本或连接外部分析服务。

在项目根目录下运行。用受控 Python 3.11 或以上解释器的绝对路径设置 `$python`，用程序旁 `AgentSkills/dotnet-engineering/scripts/evidence.py` 的绝对路径设置 `$evidence`。将示例文件名换成本项目的实际相对路径。输入文件须为独立普通文件，输出仅可在已有目录中新建。证据包可能包含路径、符号和内部资料，请将原件留在获准的本地目录内。

## 采集和比较

```powershell
& $python -I -B -S $evidence bundle Original.dll --output original.json
& $python -I -B -S $evidence bundle Original.dll --candidate Rebuilt.dll --output pair.json
& $python -I -B -S $evidence compare original.json pair.json --output delta.json
& $python -I -B -S $evidence unknowns pair.json --output unknowns.json
```

采集时，REA 在一次私有会话内读取程序集快照，产生文件、托管成员、互操作声明及托管图证据。指定 `--candidate` 时，REA 还会比较原件与候选文件。保留完整的 `get_evidence_bundle` 输出供后续使用。不要将工具摘要、留存引用、单条 Evidence 或手写结果当作证据包。

比较两个包的 `compare_bundles` 和比较两个文件的 `compare_artifacts` 各有用途。前者检查证据集合的变化，后者提供结构核对依据。静态比较无法证明运行行为一致。

默认比较时，只出现在一侧的记录会被 REA 标为 `unknown`。需要比较明确对应的观察记录时，给 `compare` 增加 `--request pairs.json`，其中 `record_pairs` 数组的每项包含从左右包中分别选取的 `left_evidence_id` 和 `right_evidence_id`。只传实际的一对一关系。查看结果原件中的 `normalized_result.changes` 区分记录变更和未决差异。

## 追踪未知项和核对规格

下列命令通过 `import_evidence_bundle` 在新的私有 REA 会话内校验并恢复原包，再向同一会话发起查询。导入只恢复包内实际登记的问题。即使 `list_unknowns` 返回空数组，仍要检查各条证据的覆盖范围和限制。

```powershell
& $python -I -B -S $evidence resolve pair.json --request question.json --output resolution.json
& $python -I -B -S $evidence verify pair.json --request specification.json --output verification.json
```

- `question.json` 仅含 `unknown_id`，其值取自 `unknowns.json` 的 `items` 中要核对的实际条目。`verify_unknown_resolution` 返回 `valid`、`truthVerified` 和原生问题记录。此操作不改变问题状态。
- `specification.json` 使用 REA 的 `specification` 对象。下方的占位值须替换为 `pair.json` 的 `records` 中目标 `compare_artifacts` 的真实 `evidence_id`。不要填入文件 SHA-256 或其他包中的标识。

```json
{
  "specification": {
    "name": "库结构",
    "claims": [{
      "kind": "structural-artifact",
      "dimension": "overall",
      "claim_id": "library.shape",
      "title": "比较原件和重建产物的结构",
      "comparison_evidence_id": "<所选比较记录的 evidence_id>"
    }]
  }
}
```

查看 `verify_reconstruction` 结果的 `normalized_result.status` 和 `claims.items`。只有 `pass` 表示声明的条件全部通过，`fail` 表示至少一项失败，`unknown` 表示证据不足。即使字节相同，某些资源的可用性仍可能无法确认。

## 事项和覆盖

这两个操作把完整包嵌入私有请求副本，使用官方 CLI 的 `--json --no-retain` 文件接口。请求不能自行提供 `evidence_bundle`。

```powershell
& $python -I -B -S $evidence ledger pair.json --output ledger.json
& $python -I -B -S $evidence coverage pair.json --request boundary.json --output coverage.json
```

`build_reconstruction_obligation_ledger` 默认提交空的 `reviewed_obligations`、`manifest.bindings` 和 `manifest.contradictions`，由 REA 从真实图中提取候选事项。可另传 `--request review.json` 提供这两项顶层字段及实际审阅资料。查看 `normalized_result.obligations` 和 `reports` 追踪缺少的责任归属、验证和未决项。候选项不等于已验证项，空清单也不能说明已完成。

以下 `boundary.json` 声明一个需要公共接口、匹配声明及构建证明的边界。示例故意未提供证明，`evaluate_reconstruction_coverage` 应返回 `partial`。有实际证明时按官方格式填写对应字段，查看返回的 `status` 和 `reasons`。

```json
{
  "boundary_id": "cs",
  "coverage": {
    "artifacts": [], "surfaces": [], "owners": [], "claims": [],
    "verifier_contracts": [], "verifier_results": [], "residual_unknown_ids": [],
    "contradictions": [], "package_proofs": [],
    "boundaries": [{
      "boundary_id": "cs", "title": "托管库",
      "required_surface_ids": ["api"], "required_claim_ids": ["match"],
      "required_package_proof_kinds": ["build"],
      "allowed_dispositions": [], "allowed_unknown_ids": []
    }]
  }
}
```

## 结果边界

程序集上限为每份 32 MiB，UTF-8 JSON 输入和结果上限为每份 4 MiB。保持原包完整，超出限制时不会截断发布。终端 `ok` 只表示工具调用成功且原件已写入。核验不通过、部分覆盖和未知项均保留官方结论。文件越界、损坏、变动、已存在或原生拒绝时，命令返回非零且不发布结果。
