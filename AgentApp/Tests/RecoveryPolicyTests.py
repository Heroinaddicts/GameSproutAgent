"""Policy invariants at the relay boundary. No provider or desktop required."""
import hashlib
import tempfile
import copy
import json
import shutil
import sys
import unittest
from itertools import permutations
from types import SimpleNamespace
from unittest.mock import patch
from pathlib import Path
from xml.etree import ElementTree

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import budget_guard as guard
from NativeCorrectionTests import request as proposal, CALL, packets, frames
from ContextProjectionTests import MAP, document, request, user
from BudgetRelayTests import TICKET_DEFINITIONS, VIEW_INPUTS, WORK_TOOLS, ticket_call_policy, workflow_summary
from CoordinatorOutputTests import ticket_declarations


class TicketGroupingTests(unittest.TestCase):
    """Exercise the relay validator across host grants without starting a server per pair."""
    def setUp(self):
        self.grants = ticket_call_policy()
        self.tools = ticket_declarations(guard)
        workflow = workflow_summary(2)
        self.context = dict(relative_directories=["src"],isolated_work_order=True,isolated_executor=True,
                            work_state=dict(ticket=dict(number=1,revision=2,kind="execute",phase="running"),
                                            workspace_id="bound",workflow=workflow))
        self.args = {
            "ticket_list_directory":dict(path="src/include"), "ticket_find_files":dict(pattern="*.cpp",path="src"),
            "ticket_search_text":dict(query="example"), "ticket_read_file":dict(path="src/sample.cpp"),
            "ticket_checkpoint":dict(next="inspect",reason="Check the declaration."),
            "ticket_get_changes":dict(path="src/sample.cpp"),
            "ticket_create_file":dict(path="src/new.txt",content="sample"),
            "ticket_apply_patch":dict(path="src/sample.cpp",expected_version="a"*64,old_text="old",new_text="new"),
            "ticket_build":dict(system="go",cwd="src"), "run_isolated_command":dict(command="pwd",cwd="src"),
            "rea_inspect":dict(path="src/example.dll"),
            "ticket_stage_text":dict(path="src/new.txt",kind="file",text="sample"),
            "ticket_read_draft":dict(path="src/new.txt",draft_id="saved"),
            "collaboration_request":dict(action="deliver",number=1,revision=2,note="Completed review."),
        }
        self.assertEqual(guard.WORK_TOOLS,WORK_TOOLS)
        self.assertEqual(set(self.args),set(self.tools))
        self.assertEqual({k for k,v in self.grants.items() if v!="exclusive"} - self.tools.keys(),set())

    def validate(self, names, policy, expected, module=guard, *, arguments=None, stream=True, history=None,
                 evidence=None, workspace=None):
        req = dict(stream=stream,input=history or [],tools=list(self.tools.values()))
        batch = module.BatchPolicy("execute",req,ticket_reads=True,ticket_context=self.context,ticket_policy=policy)
        if history:
            batch.ticket_history = (history,dict(turn_id="running"),"thread")
        if evidence is not None:
            batch.evidence = evidence
        if workspace:
            workspace.batch_policy = batch
        fields = {("","ticket_checkpoint"):self.tools["ticket_checkpoint"]["parameters"]["properties"]}
        calls = [dict(type="function_call",status="completed",name=name,
                      arguments=json.dumps(self.args[name] if arguments is None else arguments[index]),
                      call_id=f"proposal-{index}") for index,name in enumerate(names)]
        events = frames(*calls)
        wire = module.BufferedStream(packets(*events)) if stream else json.dumps(events[-1]["response"]).encode()
        def check():
            return module.validate_governed(wire,stream,set(batch.functions),False,fields,
                                            batch_policy=batch,ticket_context=self.context,
                                            check_workspace=(lambda: module.Handler.check_workspace(workspace)) if workspace else None)
        if expected=="forward":
            self.assertEqual(check(),wire)
        elif expected=="regroup":
            with self.assertRaises(module.CorrectableBatch):
                check()
            self.assertEqual(module.tool_rejection.eligible(wire,req,batch=True),stream)
        elif expected=="scope":
            # The scope is known, the proposal is not permitted. A complete
            # native stream can be discarded, never passed to the executor.
            with self.assertRaises(module.ScopeDenied):
                check()
            self.assertEqual(module.tool_rejection.eligible(wire,req,batch=True),stream)
        else:
            self.assertEqual(expected,"reject")
            with self.assertRaises(module.ToolSelectionError) as error:
                check()
            self.assertNotIsInstance(error.exception,module.CorrectableSelection)

    @staticmethod
    def five_queries():
        return [("ticket_find_files",dict(pattern=pattern,path="src")) for pattern in ("*.cpp","*.h","*.md")] + [
            ("ticket_list_directory",dict(path=path)) for path in ("src","src/include")]

    def test_scoped_inspection_with_five_queries_forwards_unchanged(self):
        calls = [("rea_inspect",dict(path="src/example.dll")),*self.five_queries()]
        for ordered in permutations(calls):
            names, arguments = zip(*ordered)
            self.validate(names,self.grants,"forward",arguments=arguments)
        names, arguments = zip(*calls)
        self.validate(names,self.grants,"forward",arguments=arguments,stream=False)

    def test_query_group_does_not_extend_inspection_permissions(self):
        inspect,read,create = "rea_inspect","ticket_read_file","ticket_create_file"
        self.validate((inspect,create),self.grants,"forward")
        # Ordinary file queries may see siblings. The same grouping grant does
        # not extend the inspection handler's scope to the other component.
        outside = "sibling/example.dll"
        self.args[read] = dict(path=outside)
        self.validate((read,inspect),self.grants,"forward")
        self.args[inspect] = dict(path=outside)
        self.validate((inspect,read),self.grants,"scope")
        self.args[inspect] = dict(path="src/example.dll")
        self.validate((inspect,read),{read:"query"},"reject")
        self.context["work_state"]["workflow"] = workflow_summary(2,denied_tools=[inspect])
        self.validate((inspect,read),self.grants,"reject")

    def test_workspace_operation_with_five_queries_forwards_unchanged(self):
        calls = [("run_isolated_command",dict(command="pwd",cwd="src")),*self.five_queries()]
        for stream in (True,False):
            for ordered in (calls,calls[1:]+calls[:1]):
                with self.subTest(stream=stream,first=ordered[0][0]):
                    names, arguments = zip(*ordered)
                    self.validate(names,self.grants,"forward",arguments=arguments,stream=stream)

    def test_create_and_read_same_file_require_regrouping(self):
        create = ("ticket_create_file",dict(path="src/new.txt",content="new"))
        for path in ("src/new.txt","SRC/New.TXT"):
            read = ("ticket_read_file",dict(path=path))
            for pair in ((create,read),(read,create)):
                names, arguments = zip(*pair)
                with self.subTest(path=path,first=names[0]):
                    self.validate(names,self.grants,"regroup",arguments=arguments)

    def test_project_root_command_does_not_expand_write_scope(self):
        self.context["relative_directories"] = ["Service","Common"]
        read = dict(path="Common/input.txt")
        self.validate(("run_isolated_command","ticket_read_file"),self.grants,"forward",
                      arguments=[dict(command="pwd",cwd="."),read])
        for path,expected in (("Service/new.txt","forward"),("new.txt","scope"),("Service2/new.txt","scope")):
            with self.subTest(path=path):
                self.validate(("ticket_create_file","ticket_read_file"),self.grants,expected,
                              arguments=[dict(path=path,content="new"),read])

    def test_query_distinguishes_dotfiles_from_protected_paths(self):
        for path,expected in (("src/.gitignore","forward"),("src/.git/config","scope"),("src/.env.local","scope")):
            with self.subTest(path=path):
                self.validate(("ticket_read_file","ticket_create_file"),self.grants,expected,
                              arguments=[dict(path=path),self.args["ticket_create_file"]])

    def test_serial_limit_counts_the_operation_and_deduplicates_queries(self):
        command,read = "run_isolated_command","ticket_read_file"
        limit = guard.DOC["WorkspaceBatch"]
        self.assertEqual(limit,8)
        queries = [dict(path=f"src/input-{i}.txt") for i in range(limit)]
        for args,expected in ((queries[:-1],"forward"),(queries,"regroup"),
                              ([queries[0],dict(queries[0],public_note="Same input")],"regroup")):
            with self.subTest(size=len(args)+1):
                self.validate([command]+[read]*len(args),self.grants,expected,
                              arguments=[self.args[command],*args])

    def test_serial_cannot_replay_or_escape_the_bound_workspace(self):
        read,command,create = "ticket_read_file","run_isolated_command","ticket_create_file"
        history = [dict(type="function_call",call_id="earlier",name=command,arguments='{"command":"pwd"}'),
                   dict(type="function_call_output",call_id="earlier",output="completed")]
        self.validate((read,command),self.grants,"reject",history=history)
        with patch.dict(self.context["work_state"],edits=[dict(path=self.args[create]["path"])]):
            self.validate((read,create),self.grants,"reject")
        with patch.dict(self.context,verificationOnly=True):
            self.validate((read,"ticket_build"),self.grants,"reject")
        with patch.dict(self.context,relative_directories=["other"]):
            self.validate((read,create),self.grants,"scope")
            self.validate((read,command),self.grants,"scope")
        with patch.dict(self.context,relative_directories=[]):
            self.validate((read,create),self.grants,"reject")
            self.validate((read,command),self.grants,"reject")

    def test_only_a_live_execute_assignment_grants_serial_grouping(self):
        req = dict(tools=list(self.tools.values()))
        state = self.context["work_state"]
        def serial():
            return guard.BatchPolicy("execute",req,ticket_reads=True,ticket_context=self.context,
                                     ticket_policy=self.grants).serial
        self.assertEqual(serial(),{name for name,group in self.grants.items() if group == "serial"})
        self.assertTrue({"ticket_build","ticket_create_file","ticket_get_changes","run_isolated_command"} <= serial())
        for target,changes in ((state,dict(workspace_id="")), (state,dict(superseded=True)),
                               (state["ticket"],dict(kind="review")), (state["ticket"],dict(phase="blocked")),
                               (state["ticket"],dict(revision=3)), (state["workflow"],dict(requires_action=True)),
                               (self.context,dict(isolated_executor=False)), (self.context,dict(verificationOnly=True))):
            with self.subTest(changes=changes), patch.dict(target,changes):
                self.assertFalse(serial())

    def test_deployed_single_requires_both_definition_and_grant(self):
        build,process = "ticket_sample_alpha","ticket_sample_beta"
        additions = {"ticket_sample_measurement":("File","Single"),"ticket_sample_capture":("File","Serial"),
                     "ticket_sample_probe":("Inspect","Query"),"ticket_sample_review":("Inspect","Single"),
                     build:("Build","Serial"),process:("Process","Serial")}
        templates = {"Inspect":"rea_inspect","Build":"ticket_build","Process":"run_isolated_command"}
        for extra,(handler,_) in additions.items():
            if handler in templates:
                template = templates[handler]
                self.tools[extra] = dict(self.tools[template],name=extra)
                self.args[extra] = self.args[template].copy()
            else:
                self.tools[extra] = dict(type="function",name=extra,parameters=dict(type="object",required=["index"],
                                         properties=dict(index=dict(type="integer",minimum=1)),additionalProperties=False))
                self.args[extra] = dict(index=1)
        req = dict(tools=list(self.tools.values()))
        guard.restrict_project_tools(req,isolated_executor=True)
        self.assertTrue(additions.keys().isdisjoint(tool["name"] for tool in req["tools"]))
        source = Path(guard.__file__).parent
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for entry in ElementTree.parse(source/"budget.qrc").iter("file"):
                shutil.copyfile(source/entry.text,root/entry.get("alias",entry.text))
            rules = TICKET_DEFINITIONS.with_name("TicketSourceRules.def")
            self.assertEqual((root/rules.name).read_bytes(),rules.read_bytes())
            spec = root/TICKET_DEFINITIONS.name
            self.assertEqual(spec.read_bytes(),TICKET_DEFINITIONS.read_bytes())
            shapes = root/VIEW_INPUTS.name
            self.assertEqual(shapes.read_bytes(),VIEW_INPUTS.read_bytes())
            view = "fixture_delta"
            shapes.write_text(shapes.read_text(encoding="ascii").rstrip() +
                              f"\nREA_VIEW_INPUT({view}, 2, false)\n", encoding="ascii")
            with spec.open("a",encoding="ascii") as out:
                for extra,(handler,group) in additions.items():
                    out.write(f"TICKET_TOOL({extra}, {handler}, {group})\n")
            with patch.object(guard,"__file__",str(root/"budget_guard.py")):
                deployed = guard.sibling("budget_guard")
            grants = ticket_call_policy(spec)
            self.assertEqual(deployed.WORK_TOOLS,WORK_TOOLS | additions.keys())
            with patch("BudgetRelayTests.WORK_TOOLS",grants.keys()-{"collaboration_inbox","collaboration_request"}):
                workflow = deployed.validated_summary(workflow_summary(2),2)
            self.context["work_state"]["workflow"] = workflow
            req = dict(tools=list(self.tools.values()))
            deployed.restrict_project_tools(req,isolated_executor=True)
            deployed.workflow_menu(req,workflow,None)
            self.tools = {tool["name"]:tool for tool in req["tools"]}
            for extra,(handler,group) in additions.items():
                self.assertIn(extra,self.tools)
                pair = ("ticket_read_file",extra)
                self.validate(pair,self.grants,"reject",deployed)
                expected = "regroup" if group=="Single" else "forward"
                for ordered in (pair,pair[::-1]):
                    self.validate(ordered,grants,expected,deployed)
                if handler in ("Build","Process"):
                    with patch.dict(self.args[extra],cwd="sibling"):
                        self.validate(pair,grants,"scope",deployed)
                    with patch.dict(self.context,verificationOnly=True):
                        self.validate(pair,grants,"reject",deployed)
                    self.validate(pair,dict(grants,**{extra:"query"}),"reject",deployed)
                if handler == "Inspect":
                    self.validate((extra,"ticket_create_file"),grants,expected,deployed)
                    if group == "Query":
                        # A deployed shape never authorizes a view. Once granted
                        # by this menu, an incomplete pair may only accompany reads.
                        schema = self.tools[extra]["parameters"]["properties"]["view"]
                        mixed = (extra,"ticket_create_file")
                        with patch.dict(self.args[extra],view=view):
                            self.validate(pair,grants,"scope",deployed)
                            with patch.dict(schema,enum=[*schema["enum"],view]):
                                for stream in (False,True):
                                    self.validate(pair,grants,"forward",deployed,stream=stream)
                                    self.validate(mixed,grants,"reject",deployed,stream=stream)
                                    with patch.dict(self.args[extra],other="src/fixture.dat"):
                                        self.validate(mixed,grants,"forward",deployed,stream=stream)
                    with patch.dict(self.args[extra],view="compare",other="src/reference.dat"):
                        self.validate(pair,grants,expected,deployed)
                        for field in ("path","other"):
                            with patch.dict(self.args[extra],{field:"sibling/sample.dat"}):
                                self.validate(pair,grants,"scope",deployed)
                    with patch.dict(self.context,relative_directories=[]):
                        self.validate(pair,grants,"reject",deployed)
                    with patch.dict(workflow,allowed_tools=[name for name in workflow["allowed_tools"] if name!=extra]):
                        self.validate(pair,grants,"reject",deployed)
            self.validate((build,process),grants,"regroup",deployed)
            self.verify_deployed_process_evidence(root,deployed,grants,build,process)

    def verify_deployed_process_evidence(self, root, module, grants, build, process):
        from TicketWorkStateTests import ReceiptManifest, digest, publish_build_inputs, save

        manifest = ReceiptManifest(root,"project","actor",1,2,"bound")
        directory = manifest.path.parent
        workspace = root/"current-source"
        save(directory/"identity.json",dict(projectId="project",actorId="actor",number=1,workspaceId="bound",
                                             projectRoot=str(workspace)))
        ticket = module.ticket_module
        ticket.io_path(workspace/"src").mkdir(parents=True)
        def record(key,name,output,**facts):
            path = root/"project-tool-runs"/digest(b"actor")/(digest(f"thread\0running\0{key}".encode())+".json")
            save(path,dict(session="actor",thread="thread",turn="running",id=key,name=name,args=self.args[name],
                           ticketNumber=1,ticketRevision=2,workspaceId="bound",cwd=str(workspace),
                           ticketDirectory=str(directory),startedMs=len(manifest.entries)+1,status="completed",
                           output=json.dumps(output),**facts))
            manifest.add(path)

        def progress():
            state,evidence = ticket.tool_progress(ticket.io_path(root),"project","actor","thread",1,2,["src"],[],
                                                  active_turn="running")
            state.update(ticket=self.context["work_state"]["ticket"],workflow=self.context["work_state"]["workflow"])
            return state,evidence

        source = ticket.io_path(workspace/"src/main.go")
        source.write_bytes(b"package main\nfunc main() {}\n")
        candidate = publish_build_inputs(directory,workspace,"bound",2,"actor","thread","running","first",self.args[build])
        record("first",build,dict(kind="build",**self.args[build],mode="default",exit_code=0,
                                   ok=True,candidate_version=candidate,reused=False,evidence_kind="executed",
                                   original_call_id="first"),processCandidate=candidate)
        before,proof = progress()
        self.assertEqual(before["last_build"]["tool"],build)
        self.assertTrue(before["last_build"]["current"])
        self.context.update(agent_id="actor",work_state=before)
        row = dict(thread="thread",project="project",role="component_lead",
                   budgetPolicy=dict(window=131072,reserve=4096,margin=8),
                   pinnedContext=dict(agent_id="actor",ticket_call_policy=grants,relative_directories=["src"]))
        policy = root/"sessions.json"
        save(policy,dict(agents=dict(actor=row)))
        handler = SimpleNamespace(server=SimpleNamespace(policy=policy,ticket_context=progress),
                                  workspace_binding=(row,()),governed_stage="execute")
        read = "ticket_read_file"
        # Even after native history has been compacted, spelling out defaults
        # and changing the call ID must not authorize a second execution.
        with patch.dict(self.args[build],fresh=False,mode="default"):
            self.validate((read,build),grants,"reject",module,evidence=proof)
        self.validate((read,process),grants,"forward",module,evidence=proof,workspace=handler)
        source.write_bytes(b"package main\nfunc main() { println(2) }\n")
        record("later",process,dict(exit_code=0),workspaceChanged=True)
        after,updated = progress()
        self.assertFalse(after["last_build"]["current"])
        self.assertEqual(set(updated["submitted"]),{"first","later"})
        # An intervening receipt invalidates a previously admitted response.
        self.validate((read,process),grants,"reject",module,evidence=proof,workspace=handler)
        self.context["work_state"] = after
        with patch.dict(self.args[process],command="  pwd  ",public_note="Check again"):
            self.validate((read,process),grants,"reject",module,evidence=updated)

    def test_ordered_menu_pairs(self):
        for names in permutations(self.tools,2):
            kinds = [self.grants[name] for name in names]
            if "exclusive" in kinds:
                expected = "reject"
            elif "single" in kinds or kinds.count("serial") > 1:
                expected = "regroup"
            else:
                expected = "forward"
            with self.subTest(names=names,expected=expected):
                self.validate(names,self.grants,expected)

    def test_only_explicit_host_grants_can_authorize_grouping(self):
        first, second = "ticket_find_files","ticket_list_directory"
        missing = self.grants.copy()
        del missing[second]
        for policy in (None,[],missing,{first:"query",second:"unknown"},{first:"query",second:True}):
            with self.subTest(policy=policy):
                self.validate((first,second),policy,"reject")
        self.validate((first,second),dict(self.grants,**{second:"single"}),"regroup")
        for single in ("run_isolated_command","ticket_build","ticket_get_changes","ticket_create_file",
                       "ticket_checkpoint"):
            with self.subTest(single=single):
                self.validate((first,single),dict(self.grants,**{single:"query"}),"reject")
        for name in ("ticket_checkpoint","rea_inspect","ticket_apply_patch"):
            self.validate((first,name),dict(self.grants,**{name:"serial"}),"reject")
        self.context["work_state"]["workflow"] = workflow_summary(2,denied_tools=[second])
        self.validate((first,second),self.grants,"reject")

    def test_scope_denial_is_distinct_from_unverified_single_arguments(self):
        command = "run_isolated_command"
        for cwd in ("../src","src2"):
            self.args[command] = dict(command="pwd",cwd=cwd)
            self.validate(("ticket_read_file",command),self.grants,"scope")
        for args in ({},dict(command=" "),dict(command=42),dict(command="pwd",shell="unbound")):
            with self.subTest(args=args):
                self.args[command] = args
                self.validate(("ticket_read_file",command),self.grants,"reject")


class RecoveryPolicyTests(unittest.TestCase):
    def setUp(self):
        self.req = request([user("继续", "live")])
        self.req["model"] = "fixture"
        self.req["tools"] = [{"name":"create_file", "type":"function"}]
        guard.bind_create_file(self.req["tools"][0], MAP, "output")

    def test_host_window_reserve_and_margin_are_authoritative(self):
        policy = dict(window=98304,reserve=6000,margin=31)
        checked = guard.budget_policy({"budgetPolicy":policy})
        self.assertEqual(guard.request_limits(checked,131072,None),(98304,6000,92273))
        self.assertEqual(guard.request_limits(checked,16000,5000),(16000,4000,11969))
        self.assertEqual(guard.request_limits(checked,16000,10),(16000,10,15959))
        for fields in ({}, {"reserve":0}, {"margin":True}, {"window":-1}, {"reserve":24577}, {"new":1}):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                guard.budget_policy({"budgetPolicy":{**policy,**fields}} if fields else {})

    def test_deployed_document_limits_are_complete_and_unambiguous(self):
        source = Path(__file__).resolve().parents[1]/"Modules"/"Shared"/"DocumentLimits.def"
        with tempfile.TemporaryDirectory() as folder, patch.object(guard,"__file__",str(Path(folder)/"budget_guard.py")):
            spec = Path(folder)/source.name
            valid = source.read_text(encoding="ascii")
            spec.write_text(valid,encoding="ascii")
            self.assertEqual(guard.load_document_limits(),guard.DOC)
            no_batch = "\n".join(line for line in valid.splitlines() if "WorkspaceBatch" not in line)
            for invalid in (no_batch, valid.split("\n",1)[1], valid + valid, valid + "\nDOCUMENT_LIMIT(Other, 1)",
                            valid.replace("MaxParts, 64","MaxParts, 0")):
                spec.write_text(invalid,encoding="ascii")
                with self.assertRaises(ValueError):
                    guard.load_document_limits()

    def test_plan_requires_a_current_development_grant_and_live_definition(self):
        def menu(live=True, **changes):
            ctx = dict(agent_id="worker",session_id="worker",agent_role="component_lead",project_id="project",
                       workspace_roots=["/fixture"],allow_plan=True)
            ctx.update(changes)
            plan = dict(type="function",name="update_plan")
            req = request([user("Explain the convention", "live"),dict(type="additional_tools",tools=[plan])])
            req["tools"] = [dict(type="function",name="read_file")] + ([plan] if live else [])
            guard.bind_session_tools(req,ctx,{"project":[dict(id="worker",role="component")]})
            self.assertEqual(req["input"][-1]["tools"],[])
            return {t["name"] for t in req["tools"]}
        self.assertEqual(menu(),{"read_file","update_plan"})
        for policy in (dict(live=False),dict(allow_plan=False),dict(verificationOnly=True),
                       dict(output_only=True),dict(agent_role="read"),dict(agent_role="test")):
            with self.subTest(policy=policy):
                self.assertEqual(menu(**policy),{"read_file"})

    def test_types_are_classified_at_the_validator_not_by_matching_messages(self):
        for args, code in ((dict(part=True,final=False), "section_fields"),
                           (dict(part=1,final="false"), "section_fields"),
                           (dict(part=1,final=True,content="x"*32769), "section_size")):
            with self.assertRaises(guard.ToolSelectionError) as exc:
                guard.check_output_action({"name":"create_file"}, MAP,
                                          dict({"path":"@output/"+MAP["output_filename"], "content":"a"}, **args))
            self.assertEqual(exc.exception.reason, code)
        self.assertIsNone(guard.ToolSelectionError("section_fields").reason)

    def test_evidence_not_prose_controls_the_cursor(self):
        items = document(MAP["output_filename"])[:2]
        req = copy.deepcopy(self.req)
        req["input"].extend(items)
        self.assertEqual(guard.pin_document_cursor(req, MAP), 2)
        req = copy.deepcopy(self.req)
        req["input"].extend([*items, dict(items[-1],call_id="unknown")])
        self.assertIsNone(guard.pin_document_cursor(req, MAP))
        self.assertNotIn("enum",req["tools"][0]["parameters"]["properties"]["part"])
        self.assertNotIn("enum",self.req["tools"][0]["parameters"]["properties"]["part"])

    def test_replayed_page_requires_an_exact_native_receipt_and_binding(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        store = guard.NativeCorrections(guard.task_usage.Ledger(Path(scratch.name)/"provider-usage.jsonl"))
        key, binding, billing = ("actor","thread","turn"), b"ticket-grants", "a"*64
        target = ("file",1,80)
        token = store.issue(key,binding,billing,"read",requested_read=target,proposal=bytes(32))
        self.assertRegex(token,r"^[0-9a-f]{64}$")
        receipt = hashlib.sha256(bytes.fromhex(token)).digest()
        self.assertEqual(store.requested_read(key,receipt),target)
        self.assertIsNone(store.requested_read(("actor","thread","other"),receipt))
        for wrong in (None,bytes(32),token.encode(),b"rejected"):
            self.assertIsNone(store.requested_read(key,wrong))
            with self.assertRaises(ValueError):
                store.consume(key,binding,billing,wrong,proposal=bytes(32))
        with self.assertRaises(ValueError):
            store.consume(key,b"other",billing,receipt,proposal=bytes(32))
        self.assertIsNone(store.requested_read(key,receipt))
        with self.assertRaises(ValueError):
            store.consume(key,binding,billing,receipt,proposal=bytes(32))
        self.assertFalse(store.issue(key,binding,billing,"read",proposal=bytes(32)))

        key = ("actor","thread","fresh-turn")
        fresh = store.issue(key,binding,billing,"read",requested_read=target,proposal=bytes(32))
        self.assertNotEqual(fresh,token)
        receipt = hashlib.sha256(bytes.fromhex(fresh)).digest()
        self.assertEqual(store.requested_read(key,receipt),target)
        self.assertEqual(store.consume(key,binding,billing,receipt,proposal=bytes(32)),"read")
        self.assertIsNone(store.requested_read(key,receipt))
        with self.assertRaises(ValueError):
            store.consume(key,binding,billing,receipt,proposal=bytes(32))
        self.assertFalse(store.issue(key,binding,billing,"read",proposal=bytes(32)))

    def test_only_complete_unreleased_native_stream_is_correctable(self):
        payload = proposal()
        def eligible(wire, req=payload):
            return guard.tool_rejection.eligible(guard.BufferedStream(wire),req,batch=False)
        wire = packets(*frames(CALL))
        self.assertTrue(eligible(wire))
        self.assertFalse(eligible(packets(*frames(CALL)[:-1])))
        self.assertFalse(eligible(wire,dict(payload,stream=False)))
        text = {"type":"response.output_text.delta","delta":"visible"}
        self.assertFalse(eligible(packets(text,*frames(CALL))))
        with self.assertRaises(ValueError):
            eligible(wire[:-2])

    def test_uncompacted_history_is_untouched_even_when_large(self):
        messages=[user("task","old"),
                  dict(type="function_call",name="read_file",call_id="large",arguments="{}"),
                  dict(type="function_call_output",call_id="large",output="evidence"*100000),
                  user("next","live")]
        payload=request(messages)
        before=copy.deepcopy(payload)
        self.assertEqual(guard.project_request(payload,{**MAP,"output_only":False}),{})
        self.assertEqual(payload,before)

    def test_recovered_progress_is_bound_to_the_original_ticket(self):
        import ticket_context
        source = dict(session="s",thread="t",turn="prior",number=1,notes=["old","a","b","c"*650])
        def visible(data):
            return ticket_context.recovery_progress(data,"s","t","prior",1)
        self.assertEqual(visible(source),["a","b","c"*600])
        for changes in (dict(session="wrong"),dict(thread="other"),dict(turn="new"),dict(number=True),
                        dict(number=2),dict(notes="injected")):
            self.assertEqual(visible(dict(source,**changes)),[])
        self.assertEqual(visible(None),[])


if __name__ == "__main__":
    unittest.main()
