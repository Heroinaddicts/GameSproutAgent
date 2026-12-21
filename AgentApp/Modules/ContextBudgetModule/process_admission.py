"""Process identity, settlement and admission shared by receipt projection and live requests."""
import hashlib
import json


def unique_object(pairs):
    value = dict(pairs)
    if len(value) != len(pairs):
        raise ValueError("Duplicate process field")
    return value


def blocked(state):
    pending = state.get("pending_count",0)
    blocked_count = state.get("blocking_pending_count",0)
    return (state.get("receipt_evidence_unavailable") or type(pending) is not int or type(blocked_count) is not int
            or pending and "blocking_pending_count" not in state or not 0<=blocked_count<=pending or blocked_count>0)


def process_key(name, arguments, build_tools):
    """Compare the same operation in a native call and in a host receipt, without retaining the command."""
    values = dict(arguments)
    values.pop("public_note",None)
    cwd = values.pop("cwd",None)
    if isinstance(values.get("command"),str):
        values["command"] = values["command"].strip()
    fresh = False
    if name in build_tools:
        values.setdefault("mode","default")
        fresh = values.pop("fresh",False) is True or values["mode"] == "test"
    return name,cwd,hashlib.sha256(json.dumps(values,sort_keys=True,allow_nan=False).encode()).hexdigest(),fresh


def process_target(key, roots):
    name,cwd,parameters,_ = key
    return name,(roots[0] if roots else ".") if cwd is None else cwd,parameters


def check_process(context, evidence, turn_items, name, args, process_key, file_version, error):
    # Match both native history and current-turn receipts retained through
    # compaction. Changing the call ID or spelling out cwd is not progress.
    state = context["work_state"]
    if blocked(state):
        raise error("无法确认工作区已有执行结果，待核对后再提交。")
    roots = context.get("relative_directories")
    requested = process_key(name,args)
    target = process_target(requested,roots)
    contract = state.get("ticket",{}).get("delivery_contract",{})
    forced = contract.get("verification") in ("build","test")
    def repeated(key,previous):
        if key in evidence.get("not_started",()):
            return False
        if not previous or process_target(previous,roots) != target:
            return False
        # A cache preference cannot bypass an actual run. Only a verified
        # cache hit can be followed by a stronger, explicit fresh request.
        return forced or previous[-1] or not requested[-1] or key not in evidence.get("reused",())
    submitted = evidence.get("submitted",{})
    verified = {key for key,value in submitted.items() if repeated(key,value)}
    matches = verified.copy()
    for item in turn_items:
        if item.get("type") != "function_call" or item.get("name") != name or item.get("namespace"):
            continue
        try:
            previous = json.loads(item["arguments"],object_pairs_hook=unique_object)
            if not isinstance(previous,dict):
                raise ValueError()
            if repeated(item["call_id"],process_key(name,previous)):
                matches.add(item["call_id"])
        except (KeyError,TypeError,ValueError,RecursionError):
            raise error("无法核对本轮已有工单操作。") from None
    if not matches:
        return
    if matches == verified and verified <= evidence.get("rebuild",set()):
        workspace,path,version = evidence["changed_source"]
        if file_version(workspace,path) == version:
            return
    raise error("本轮已提交该操作，不能重复执行。")


def pending_operation(pending, row, entry, roots, executed, command):
    """Only the original receipt can end an unconfirmed execution."""
    status = row["status"]
    candidate = row.get("process_candidate")
    target = process_target(row["process"],roots)
    operation = target,candidate
    if status in ("running","unknown","cancelled"):
        stopped = status=="cancelled"
        slot = ("cancelled",operation) if stopped else (row["turn"],row["call_id"],status)
        if row.get("settled") and not command:
            # The host has already retired this exact reservation. Its
            # remaining obligation is verification of the target, not a
            # replay of a possibly inaccessible prior candidate.
            slot = ("settled",target)
        pending[slot] = {**entry,"candidate_version":candidate,
                         "outcome":"recheck" if stopped else "confirm_before_retry"}
        if row.get("settled"):
            pending[slot]["process_settled"] = True
    elif (status=="completed" and candidate
          and (executed or command and row.get("workspace_changed") is False)):
        pending.pop(("cancelled",operation),None)
        if executed:
            settled = pending.get(("settled",target))
            if settled and settled["call_id"]!=row["call_id"]:
                del pending["settled",target]
