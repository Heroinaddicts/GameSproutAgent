"""Project executor evidence without conflating attempts, results and obligations."""
from collections import deque
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import time


def digest(value):
    return hashlib.sha256(value).hexdigest()


def version(value):
    return isinstance(value,str) and re.fullmatch("[0-9a-f]{64}",value) is not None


def build_diagnostics(body):
    """Select original numbered output lines. Preserve locations in long compiler/build logs."""
    output = body.get("output")
    if not isinstance(output, str) or not output:
        return {}
    lines = output.splitlines()
    if not lines:
        return {}
    # A location works for localized toolchains; severity words also cover linker and build-system errors.
    location = re.compile(r":\d+(?::\d+)?:|\(\d+(?:,\d+)?\)\s*:|\b(?:error|fatal|failed)\b", re.I)
    hits = [i for i,line in enumerate(lines) if location.search(line)]
    ordered = [*hits[:3], *hits[-2:], 0, len(lines)-1, len(lines)-2, *range(len(lines))]
    selected = list(dict.fromkeys(i for i in ordered if i >= 0))[:8]
    excerpt = []
    for i in sorted(selected):
        line = lines[i]
        entry = {"line":i+1, "text":line[:240]}
        if len(line) > 240:
            entry["omitted_chars"] = len(line)-240
        excerpt.append(entry)
    return {"lines":excerpt, "omitted_lines":len(lines)-len(excerpt), "source_truncated":body.get("truncated") is True}


def failure_evidence(body):
    detail = {}
    for key in ("code","message","error"):
        value = body.get(key)
        if isinstance(value,str) and value:
            detail[key] = value[:320]
            if len(value)>320:
                detail[key+"_omitted_chars"] = len(value)-320
            elif type(body.get(key+"_omitted_chars")) is int:
                detail[key+"_omitted_chars"] = body[key+"_omitted_chars"]
    if type(body.get("exit_code")) is int:
        detail["exit_code"] = body["exit_code"]
    return detail


def process_header(row, header):
    """Read host-only reservation facts. Command output can never release an execution."""
    if "started" in row:
        if (row["started"] is not False or header["status"] not in ("failed","cancelled")
                or "processAction" in row or "processCandidate" in row):
            return False
        header["not_started"] = True
    if "processCandidate" in row:
        if not version(row["processCandidate"]):
            return False
        header["process_candidate"] = row["processCandidate"]
    if "processSettled" in row or header["status"]=="cancelled":
        try:
            output = json.loads(row["output"])
        except (KeyError,TypeError,ValueError,RecursionError):
            output = None
        interrupted = isinstance(output,dict) and output.get("code")=="PROCESS_INTERRUPTED"
        if "processSettled" in row or interrupted:
            if (not interrupted or row.get("processSettled") is not True or header["status"]!="cancelled"
                    or not version(row.get("processAction")) or not version(row.get("processCandidate"))):
                return False
            header["settled"] = True
    return True


def _machine_directory(key, name):
    import winreg
    for view in (winreg.KEY_WOW64_64KEY, winreg.KEY_WOW64_32KEY):
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,key,0,winreg.KEY_READ | view) as handle:
                value,kind = winreg.QueryValueEx(handle,name)
                if kind == winreg.REG_SZ and Path(value).is_absolute():
                    return Path(value)
        except OSError:
            continue
    return None


def _git_command():
    # Same installation order as TicketSource::machineGit and the deployment
    # tool. Remote inference and project settings never select the executable.
    env = {"GIT_TERMINAL_PROMPT":"0"}
    if os.name != "nt":
        return "/usr/bin/git",env
    roots = [_machine_directory(r"SOFTWARE\GitForWindows","InstallPath")]
    for name in ("ProgramFilesDir","ProgramFilesDir (x86)"):
        base = _machine_directory(r"SOFTWARE\Microsoft\Windows\CurrentVersion",name)
        if base:
            roots.append(base/"Git")
    for root in roots:
        if root:
            for folder in ("cmd","bin"):
                program = root/folder/"git.exe"
                if program.is_file() and os.access(program,os.X_OK):
                    env.update(GIT_CONFIG_NOSYSTEM="1",GIT_CONFIG_GLOBAL=os.devnull,GIT_ATTR_NOSYSTEM="1",
                               GIT_NO_REPLACE_OBJECTS="1")
                    return str(program),env
    raise FileNotFoundError("无法定位受控的 Git 程序")


class SourceRules:
    """Use the host's TicketPaths rules and TicketSource read-only Git invocation."""
    device = re.compile(r"^(con|prn|aux|nul|conin\$|conout\$|clock\$|(com|lpt)[0-9¹²³])\s*(\.|$)",re.I)

    def __init__(self, lines, reserved_output):
        self.reserved_output = reserved_output
        values = {name:[] for name in ("EXACT","PREFIX","SUFFIX","GIT_ARG")}
        for line in lines:
            rule = re.fullmatch(r'([A-Z_]+)\("([^"\\]+)"\)',line)
            if not rule or rule[1] not in values:
                raise ValueError("无效的源码枚举规则")
            values[rule[1]].append(rule[2])
        if not all(values.values()) or "ls-files" not in values["GIT_ARG"]:
            raise ValueError("缺少源码枚举规则")
        self.exact = frozenset(values["EXACT"])
        self.prefix = tuple(values["PREFIX"])
        self.suffix = tuple(values["SUFFIX"])
        self.git_args = tuple(values["GIT_ARG"])

    def allowed(self, part):
        name = part.lower()
        return name not in self.exact and not name.startswith(self.prefix) and not name.endswith(self.suffix)

    def safe(self, path):
        return (len(path.encode("utf-16-le")) <= 8192 and not re.search(r'[\\<>:"|?*\x00-\x1f]',path)
                and all(part and not part.endswith(("."," ")) and not self.device.match(part)
                        for part in path.split("/")))

    @staticmethod
    def repository(workspace):
        for root in (workspace,*workspace.parents):
            try:
                (root/".git").stat()
                return root
            except FileNotFoundError:
                continue
        return None

    def git_files(self, workspace, root, deadline):
        # No PATH lookup, inherited Git overrides, credentials or hooks. The
        # caller must never turn an incomplete listing into a changed input.
        program,env = _git_command()
        result = subprocess.run([program,"-C",str(workspace),*self.git_args],
                                env=env, stdin=subprocess.DEVNULL, capture_output=True,
                                creationflags=subprocess.CREATE_NO_WINDOW if os.name=="nt" else 0,
                                timeout=max(0,deadline-time.monotonic()))
        listing = result.stdout
        if (result.returncode or result.stderr or listing and not listing.endswith(b"\0")
                or not listing and root!=workspace and any(workspace.iterdir())):
            raise ValueError("无法核实 Git 源码清单")
        for raw in listing.split(b"\0"):
            if time.monotonic()>deadline:
                raise TimeoutError()
            if not raw:
                continue
            path = raw.decode("utf-8")
            parts = path.split("/")
            if not all(map(self.allowed,parts)):
                continue
            if not self.safe(path):
                raise ValueError("不支持的源码路径")
            # Skip links, deleted index entries and submodules just as TicketSource does.
            actual = workspace
            try:
                for part in parts:
                    actual = actual/part
                    info = actual.lstat()
                    if stat.S_ISLNK(info.st_mode) or getattr(info,"st_file_attributes",0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                        break
                else:
                    if stat.S_ISREG(info.st_mode):
                        yield path
            except (FileNotFoundError,NotADirectoryError):
                continue

    def source_files(self, workspace, deadline):
        root = self.repository(workspace)
        if root is not None:
            yield from self.git_files(workspace,root,deadline)
            return
        folders = [(workspace,"")]
        while folders:
            directory,prefix = folders.pop()
            with os.scandir(directory) as entries:
                for entry in entries:
                    if time.monotonic()>deadline:
                        raise TimeoutError()
                    path = prefix+entry.name
                    if not self.allowed(entry.name) or not self.safe(path) or entry.is_symlink():
                        continue
                    if entry.is_dir(follow_symlinks=False):
                        folders.append((entry.path,path+"/"))
                    elif entry.is_file(follow_symlinks=False):
                        yield path


def target(arguments, roots):
    return dict(system=arguments.get("system"),mode=arguments.get("mode","default"),
                cwd=arguments.get("cwd",roots[0] if roots else "."))


def build_fact(row, roots):
    body = row.get("result",{})
    request = target(row["build_args"],roots)
    identity = tuple(request.values())
    if not all(isinstance(v,str) and v for v in identity):
        identity = (row["turn"],row["call_id"])
    candidate = row.get("process_candidate")
    result = body.get("kind") == "build" and type(body.get("exit_code")) is int
    matched = (result and version(candidate) and body.get("candidate_version") == candidate
               and isinstance(body.get("cwd"),str) and target(body,roots) == request and len(identity)==3)
    executed = (matched and row["status"] == "completed" and body["exit_code"] == 0 and body.get("ok") is True
                and body.get("evidence_kind") == "executed" and body.get("reused") is False
                and body.get("original_call_id") == row["call_id"]
                and (request["mode"]!="test" or body.get("source_read_only") is True))
    return identity,request,result,matched,executed


def inputs_current(directory, workspace, row, read_state, unique_fields, current_version, rules):
    """The host publishes only its last successful manifest. Never infer it from an exit code."""
    body = row["result"]
    revision = row["ticketRevision"]
    proof = directory / f"build-inputs-{revision}.json"
    try:
        stamp = proof.lstat()
        if not stat.S_ISREG(stamp.st_mode) or not stat.S_ISDIR(workspace.lstat().st_mode):
            return None
        manifest = json.loads(read_state(proof),object_pairs_hook=unique_fields)
        execution = digest(json.dumps([row[k] for k in ("session","thread","turn","call_id")],
                                      ensure_ascii=False,separators=(",",":")).encode())
        binding = dict(workspaceId=row["workspaceId"],revision=revision,root=row["cwd"],
                       callId=row["call_id"],execution=execution,candidate=row["process_candidate"],
                       system=body["system"],cwd=body["cwd"],mode=body.get("mode","default"),
                       originalCallId=body["original_call_id"],reused=body["reused"],evidenceKind=body["evidence_kind"])
        if binding["mode"]=="test":
            binding["source_read_only"] = True
        if not isinstance(manifest,dict) or any(type(manifest.get(k)) is not type(v) or manifest[k]!=v
                                                for k,v in binding.items()):
            return None
        files = manifest["files"]
        if (not isinstance(files,dict) or not files or not all(map(version,files.values()))
                or digest(json.dumps(sorted(files.items()),separators=(",",":")).encode()) != binding["candidate"]):
            return None
        # This is an inference-time snapshot, not the host's final signing scan.
        # Only read bytes for declared inputs. Bound the cost of checking
        # membership and hashes on every request in a large project.
        deadline = time.monotonic()+1.5
        live = {path for path in rules.source_files(workspace,deadline) if not rules.reserved_output(path)}
        matched = live == files.keys()
        for path,expected in files.items():
            if (time.monotonic()>deadline or not rules.safe(path) or rules.reserved_output(path)
                    or not all(map(rules.allowed,path.split("/")))):
                return None
            if path not in live:
                continue
            actual = current_version(workspace,path)
            if actual is None:
                return None
            if actual != expected:
                matched = False
        after = proof.lstat()
        if (after.st_dev,after.st_ino,after.st_ctime_ns)!=(stamp.st_dev,stamp.st_ino,stamp.st_ctime_ns):
            return None
        return matched
    except (KeyError,OSError,TypeError,ValueError,RecursionError,subprocess.SubprocessError):
        return None


class BuildProgress:
    def __init__(self, roots, verification, rules):
        self.rules = rules
        self.roots = roots
        self.verification = verification
        self.candidate = None
        self.failures = {}
        self.history = deque(maxlen=16)
        self.verified = set()
        self.attempt = self.result = self.proof = None
        self.proof_target = None
        self.target = None
        self.matched = False

    def invalidate(self):
        self.candidate = self.proof = self.proof_target = None
        self.verified.clear()

    def observe_candidate(self,row):
        observed = row.get("process_candidate")
        if observed and observed!=self.candidate:
            self.invalidate()
            self.candidate = observed

    def observe(self,row,entry):
        body = row.get("result",{})
        identity,request,result,matched,executed = build_fact(row,self.roots)
        status = row["status"]
        self.attempt = {**entry,**request,"candidate_version":row.get("process_candidate"),**row.get("failure",{})}
        if row.get("not_started"):
            self.attempt["started"] = False
            return False,False
        self.observe_candidate(row)
        if self.proof_target==identity:
            self.proof_target = None
        if status in ("unknown","running","cancelled"):
            if identity==self.target:
                self.matched = False
            self.verified.discard(identity)
            return False,False
        if result:
            self.target = identity
            self.matched = matched and (not self.verification or
                (body.get("source_read_only") is True and request["mode"]=="test"
                 and request["system"] in ("go","cmake") and body.get("reused") is False))
            self.attempt["exit_code"] = body["exit_code"]
            self.result = {**self.attempt,"current":False}
            for k in ("artifact_path","reused","original_call_id","source_read_only"):
                if k in body:
                    self.result[k] = body[k]
            if row.get("diagnostics"):
                self.result["diagnostics"] = row["diagnostics"]
        elif identity==self.target:
            self.matched = False
        if status=="failed" or result and body["exit_code"]!=0:
            # TIMEOUT and supervisor failures can lack a regular build payload.
            # The host's original request and reservation still identify the attempt.
            self.verified.discard(identity)
            self.failures.pop(identity,None)
            self.failures[identity] = self.attempt
            self.history.append(self.attempt)
        elif result and self.matched and status=="completed" and body["exit_code"]==0 and body.get("ok") is True:
            if executed:
                self.verified.add(identity)
                self.proof = row
                self.proof_target = identity
            elif body.get("reused") is True and body.get("evidence_kind")=="prior_success":
                self.proof = row
                self.proof_target = identity
        return matched,executed

    def project(self,state,directory,workspace,read_state,unique_fields,current_version):
        if not self.attempt:
            return
        state["last_build_attempt"] = self.attempt
        current = inputs_current(directory,workspace,self.proof,read_state,unique_fields,current_version,
                                 self.rules) if self.proof else None
        state["current_build"] = None
        if current is True and self.proof_target in self.verified:
            body = self.proof["result"]
            state["current_build"] = dict(target(body,self.roots),candidate_version=self.candidate,
                                          call_id=self.proof["call_id"],reused=body["reused"])
        if self.result:
            state["last_build"] = self.result
            eligible = self.matched and self.result["candidate_version"]==self.candidate
            self.result["current"] = (eligible and current is True and self.proof_target==self.target
                                      and self.result["call_id"]==self.proof["call_id"])
            if eligible and current is None:
                self.result["current_unknown"] = True
        if self.history:
            state["build_failure_history"] = list(self.history)
            unresolved = [failure for target,failure in self.failures.items()
                          if current is False or target not in self.verified]
            if current is None:
                uncertain = [dict(system=target[0],mode=target[1],cwd=target[2],candidate_version=self.candidate)
                             for target in self.failures if target in self.verified]
                if uncertain:
                    state["unverified_build_targets"] = uncertain[-16:]
                    state["unverified_build_count"] = len(uncertain)
            if unresolved:
                state["unresolved_build_failures"] = unresolved[-16:]
                state["unresolved_build_count"] = len(unresolved)
            if state.get("last_failure") is None:
                state["last_failure"] = unresolved[-1] if unresolved else None
