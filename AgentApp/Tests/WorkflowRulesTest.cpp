#include "../Modules/Shared/WorkflowRules.h"

#include <QJsonDocument>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
using namespace WorkflowRules;

#define CHECK(...) do { if (!(__VA_ARGS__)) throw std::runtime_error( \
    "line " + std::to_string(__LINE__) + ": " #__VA_ARGS__); } while (false)

const QStringList files{"src/example.go"};
const QJsonObject comparison{{"reference","working branch"},{"difference","missing bounds check"}};
const QJsonObject hypothesis{{"cause","empty input"},{"experiment","guard the empty case"}};

QJsonObject receipt(const QString& id, bool ok, char version, const QString& mode = "default",
                    const QString& system = "go", const QString& cwd = "src") {
    return {{"kind","build"},{"system",system},{"cwd",cwd},{"mode",mode},
            {"candidate_version",QString(64,QLatin1Char(version))},{"ok",ok},{"exit_code",ok ? 0 : 1},
            {"reused",false},{"evidence_kind","executed"},{"original_call_id",id},{"output","private log"}};
}

void build(QJsonObject& state, const QString& id, bool ok, char version, const QString& mode = "default",
           const QString& system = "go", const QString& cwd = "src") {
    observe(state,"ticket_build",id,ok,receipt(id,ok,version,mode,system,cwd));
}

void reject(QJsonObject& state, const QString& action, const QJsonObject& data = {}) {
    const auto before = state;
    CHECK(!advance(state,action,data).isEmpty());
    CHECK(state == before);
}

void confirmStage(const QJsonObject& state, const QString& stage) {
    const auto info = summary(state);
    CHECK(info["stage"] == stage && info["mode"] == state["mode"]);
    CHECK(!info["next"].toString().isEmpty() && info["actions"].isArray() && info["missing"].isArray());
    CHECK(!info.contains("observedCalls"));
    CHECK(summary(QJsonDocument::fromJson(QJsonDocument(state).toJson()).object()) == info);
}

void simpleModes() {
    CHECK(initial("unexpected").isEmpty());
    CHECK(!canDeliver({},files).isEmpty());
    auto ordinary = initial("standard");
    confirmStage(ordinary,"work");
    CHECK(canDeliver(ordinary,{}).isEmpty() && canDeliver(ordinary,files).isEmpty());
    auto verifier = ordinary;
    verifier["verificationOnly"] = true;
    CHECK(!verificationOnly(ordinary) && verificationOnly(verifier));
    CHECK(checkTool(verifier,"ticket_read_file").isEmpty() && checkTool(verifier,"ticket_build").isEmpty());
    for (const auto* tool : {"ticket_create_file","ticket_apply_patch","ticket_stage_text","run_isolated_command"})
        CHECK(!checkTool(verifier,tool).isEmpty());
    returned(verifier);
    CHECK(verificationOnly(verifier) && summary(verifier)["verificationOnly"] == true);
    auto explore = initial("explore");
    confirmStage(explore,"explore");
    for (const auto* tool : {"ticket_create_file","ticket_apply_patch","ticket_stage_text",
                             "run_isolated_command","ticket_build"}) {
        CHECK(checkTool(ordinary,tool).isEmpty());
        CHECK(!checkTool(explore,tool).isEmpty());
    }
    for (const auto* tool : {"rea_inspect","ticket_read_file","ticket_read_draft","ticket_find_files","ticket_list_directory",
                             "ticket_get_changes","ticket_search_text","ticket_checkpoint","ticket_workflow"})
        CHECK(checkTool(explore,tool).isEmpty());
    CHECK(canDeliver(explore,{}).isEmpty() && !canDeliver(explore,files).isEmpty());
    reject(explore,"apply");

    auto change = initial("change");
    confirmStage(change,"build");
    observe(change,"rea_inspect","inspection",true,receipt("inspection",true,'a'));
    CHECK(!change.contains("build") && !canDeliver(change,files).isEmpty());
    reject(change,"verify",receipt("fake",true,'a'));
    CHECK(!canDeliver(change,files).isEmpty());
    for (const auto* key : {"kind","system","mode","cwd","candidate_version","exit_code","ok",
                            "reused","original_call_id","evidence_kind"}) {
        auto incomplete = receipt("a",true,'a');
        incomplete.remove(key);
        observe(change,"ticket_build","a",true,incomplete);
        CHECK(!change.contains("build"));
    }
    auto cached = receipt("cache",true,'a');
    cached["reused"] = true;
    observe(change,"ticket_build","cache",true,cached);
    observe(change,"ticket_build","wrong",true,receipt("unrelated",true,'a'));
    observe(change,"ticket_build","wrong",true,receipt("wrong",false,'a'));
    CHECK(!canDeliver(change,files).isEmpty());
    build(change,"invalid",true,'x');
    CHECK(!canDeliver(change,files).isEmpty());
    build(change,"fresh",true,'a',"plugin");
    confirmStage(change,"ready");
    observe(change,"rea_inspect","read-only",true,{{"ok",true},{"items",QJsonArray{}}});
    CHECK(!canDeliver(change,{}).isEmpty());
    CHECK(!canDeliver(change,{" "}).isEmpty());
    CHECK(canDeliver(change,files).isEmpty());
    CHECK(!change.value("build").toObject().contains("output"));
    observe(change,"ticket_stage_text","draft",true,{});
    observe(change,"ticket_apply_patch","failed",false,{});
    observe(change,"ticket_apply_patch","noop",true,{{"status","unchanged"}});
    observe(change,"run_isolated_command","read",true,{{"workspaceChanged",false}});
    CHECK(canDeliver(change,files).isEmpty());
    observe(change,"run_isolated_command","unknown",false,{});
    CHECK(!canDeliver(change,files).isEmpty());
    build(change,"again",true,'a');
    observe(change,"ticket_create_file","file",true,{{"status","added"}});
    CHECK(!canDeliver(change,files).isEmpty());
    build(change,"again2",true,'b');
    build(change,"failed",false,'b');
    CHECK(!canDeliver(change,files).isEmpty());
    build(change,"again3",true,'b');
    returned(change);
    confirmStage(change,"build");
    CHECK(!canDeliver(change,files).isEmpty());
}

void reasonAndEdit(QJsonObject& state) {
    confirmStage(state,"compare");
    reject(state,"hypothesize",hypothesis);
    reject(state,"compare",{{"reference"," "},{"difference","x"}});
    CHECK(advance(state,"compare",comparison).isEmpty());
    confirmStage(state,"hypothesize");
    CHECK(!checkTool(state,"ticket_create_file").isEmpty());
    reject(state,"hypothesize",{{"cause",QString(513,'x')},{"experiment","one"}});
    CHECK(advance(state,"hypothesize",hypothesis).isEmpty());
    reject(state,"hypothesize",hypothesis);
    confirmStage(state,"fix");
    CHECK(checkTool(state,"ticket_apply_patch").isEmpty());
    CHECK(!checkTool(state,"run_isolated_command").isEmpty());
    observe(state,"ticket_stage_text","draft",true,{});
    observe(state,"ticket_apply_patch","noop",true,{{"status","unchanged"}});
    observe(state,"ticket_apply_patch","err",false,{});
    confirmStage(state,"fix");
    observe(state,"ticket_apply_patch","edit",true,{{"status","modified"}});
    confirmStage(state,"retest");
}

void debugging() {
    auto state = initial("debug");
    CHECK(!checkTool(state,"ticket_stage_text").isEmpty());
    CHECK(!checkTool(state,"ticket_apply_patch").isEmpty());
    reject(state,"compare",comparison);
    observe(state,"ticket_build","err",false,{{"code","NO_BACKEND"}});
    build(state,"passing",true,'a');
    confirmStage(state,"reproduce");
    build(state,"red",false,'a',"test");
    reasonAndEdit(state);
    build(state,"wrong-system",true,'b',"test","cmake");
    build(state,"wrong-path",true,'b',"test","go","src/other");
    build(state,"wrong-mode",true,'b');
    build(state,"same-source",true,'a',"test");
    build(state,"unrelated",false,'b',"plugin");
    confirmStage(state,"retest");
    CHECK(state["attempts"] == 0 && !canDeliver(state,files).isEmpty());
    build(state,"green",true,'b',"test");
    confirmStage(state,"ready");
    CHECK(canDeliver(state,files).isEmpty());
    CHECK(summary(state)["comparison"] == comparison && summary(state)["hypothesis"] == hypothesis);
    returned(state);
    confirmStage(state,"retest");
    CHECK(!canDeliver(state,files).isEmpty());
    build(state,"new-green",true,'b',"test");
    CHECK(canDeliver(state,files).isEmpty());

    auto retries = initial("debug");
    reject(retries,"resume",{{"reason","unauthorized stage"}});
    build(retries,"red",false,'a');
    for (int i = 1; i <= 3; ++i) {
        reasonAndEdit(retries);
        build(retries,QString::number(i),false,char('a'+i));
        CHECK(retries["attempts"] == i);
        CHECK(!retries.contains("comparison") && !retries.contains("hypothesis"));
        CHECK(!canDeliver(retries,files).isEmpty());
    }
    confirmStage(retries,"escalated");
    const auto failed = summary(retries)["failedAttempts"].toArray();
    CHECK(failed.size() == 3 && failed.first().toObject()["callId"] == "1");
    CHECK(failed.last().toObject()["cause"] == hypothesis["cause"]);
    CHECK(!checkTool(retries,"ticket_create_file").isEmpty() && !checkTool(retries,"ticket_build").isEmpty());
    CHECK(checkTool(retries,"ticket_read_file").isEmpty());
    reject(retries,"compare",comparison);
    reject(retries,"resume",{{"reason","  "}});
    build(retries,"bypass",true,'e');
    confirmStage(retries,"escalated");
    CHECK(advance(retries,"resume",{{"reason","reviewed shared ownership"}}).isEmpty());
    CHECK(retries["attempts"] == 0 && !retries.contains("failedAttempts"));
    reasonAndEdit(retries);
    build(retries,"recovered",true,'e');
    CHECK(canDeliver(retries,files).isEmpty());
}

QJsonObject plan(const QJsonArray& items) {
    return {{"proposal","handle empty inputs"},{"design","early return"},{"items",items}};
}

QJsonObject task(const QString& id) {
    return {{"id",id},{"result","implemented"}};
}

QJsonObject verify(const QString& id, const QString& call) {
    return {{"id",id},{"callId",call},{"evidence","checked empty inputs"}};
}

QJsonObject itemAt(const QJsonObject& state, int index) {
    return summary(state)["items"].toArray().at(index).toObject();
}

void specifications() {
    auto state = initial("spec");
    const QJsonObject a{{"id","A-1"},{"requirement","empty allowed"},{"task","handler"}};
    const QJsonObject b{{"id","B.1"},{"requirement","no crash"},{"task","regression"},{"check","test"}};
    confirmStage(state,"propose");
    reject(state,"apply");
    reject(state,"propose",plan({}));
    reject(state,"propose",plan({a,a}));
    QJsonArray many;
    for (int i = 0; i < 17; ++i) {
        auto entry = a;
        entry["id"] = QString::number(i);
        many.append(entry);
    }
    reject(state,"propose",plan(many));
    for (const auto* key : {"verification","result","check","id","requirement","task"}) {
        auto bad = a;
        bad[key] = QString(257,'X');
        reject(state,"propose",plan({bad}));
    }
    auto invalid = plan({a});
    invalid["design"] = QString(1025,'x');
    reject(state,"propose",invalid);
    CHECK(!checkTool(state,"run_isolated_command").isEmpty());
    CHECK(advance(state,"propose",plan({a,b})).isEmpty());
    confirmStage(state,"apply");
    CHECK(!checkTool(state,"ticket_apply_patch").isEmpty() && !checkTool(state,"ticket_build").isEmpty());
    reject(state,"propose",plan({a}));
    reject(state,"apply",{{"build",receipt("fake",true,'a')}});
    reject(state,"task",task("A-1"));
    CHECK(advance(state,"apply",{}).isEmpty());
    confirmStage(state,"implement");
    CHECK(checkTool(state,"ticket_create_file").isEmpty());
    observe(state,"ticket_create_file","file",true,{});
    reject(state,"task",task("unknown"));
    CHECK(advance(state,"task",task("A-1")).isEmpty());
    build(state,"compile",true,'a');
    reject(state,"verify",verify("A-1","compile"));
    CHECK(advance(state,"task",task("B.1")).isEmpty());
    confirmStage(state,"verify");
    reject(state,"verify",verify("A-1","forged"));
    reject(state,"verify",verify("B.1","compile"));
    CHECK(advance(state,"verify",verify("A-1","compile")).isEmpty());
    CHECK(!canDeliver(state,files).isEmpty());
    build(state,"tests",true,'a',"test","cmake");
    CHECK(itemAt(state,0)["verified"] == true);
    CHECK(advance(state,"verify",verify("B.1","tests")).isEmpty());
    confirmStage(state,"ready");
    CHECK(canDeliver(state,files).isEmpty() && !canDeliver(state,{}).isEmpty());

    auto revision = plan({a});
    revision["reason"] = "drop B";
    reject(state,"update",revision);
    auto weaker = b;
    weaker["check"] = "build";
    revision["items"] = QJsonArray{a,weaker};
    reject(state,"update",revision);
    revision = plan({b,a});
    reject(state,"update",revision);
    revision["reason"] = "explain design";
    revision["design"] = "empty input exits before indexing";
    CHECK(advance(state,"update",revision).isEmpty());
    CHECK(!canDeliver(state,files).isEmpty());
    CHECK(advance(state,"apply",{}).isEmpty());
    CHECK(canDeliver(state,files).isEmpty() && state["version"] == 2);
    auto changed = a;
    changed["requirement"] = "empty input returns an empty result";
    const QJsonObject extra{{"id","C"},{"task","document"},{"requirement","example"}};
    revision["items"] = QJsonArray{changed,b,extra};
    revision["reason"] = "clarify behavior";
    CHECK(advance(state,"update",revision).isEmpty());
    CHECK(advance(state,"apply",{}).isEmpty());
    CHECK(itemAt(state,0)["done"] == false && itemAt(state,1)["verified"] == true);
    CHECK(itemAt(state,2)["done"] == false && state["version"] == 3);
    CHECK(advance(state,"task",task("A-1")).isEmpty());
    CHECK(advance(state,"task",task("C")).isEmpty());
    CHECK(itemAt(state,0)["requiresBuild"] == true && itemAt(state,1)["requiresBuild"] == false);
    CHECK(!summary(state)["actions"].toArray().contains("verify"));
    reject(state,"verify",verify("C","tests"));
    reject(state,"verify",verify("A-1","tests"));
    build(state,"new",true,'a');
    CHECK(summary(state)["actions"].toArray().contains("verify"));
    CHECK(advance(state,"verify",verify("A-1","new")).isEmpty());
    CHECK(advance(state,"verify",verify("C","new")).isEmpty());
    CHECK(canDeliver(state,files).isEmpty());
    auto amended = task("C");
    amended["result"] = "updated example";
    CHECK(advance(state,"task",amended).isEmpty());
    CHECK(!canDeliver(state,files).isEmpty() && itemAt(state,1)["verified"] == true);
    CHECK(advance(state,"verify",verify("C","new")).isEmpty());

    auto edited = state;
    observe(edited,"ticket_apply_patch","patch",true,{{"status","modified"}});
    CHECK(!canDeliver(edited,files).isEmpty() && itemAt(edited,0)["verified"] == false);
    auto shell = state;
    observe(shell,"run_isolated_command","command",true,{{"workspaceChanged",true}});
    CHECK(!canDeliver(shell,files).isEmpty() && itemAt(shell,1)["verified"] == false);
    auto different = state;
    build(different,"other",true,'b',"test");
    CHECK(!canDeliver(different,files).isEmpty() && itemAt(different,1)["verified"] == false);
    auto failed = state;
    build(failed,"broken",false,'a',"test");
    CHECK(!canDeliver(failed,files).isEmpty() && itemAt(failed,0)["verified"] == false);
    returned(state);
    confirmStage(state,"verify");
    CHECK(itemAt(state,0)["done"] == true && itemAt(state,1)["verified"] == false);
    CHECK(!canDeliver(state,files).isEmpty());
    reject(state,"verify",verify("C","new"));
}
} // namespace

int main() {
    try {
        simpleModes();
        debugging();
        specifications();
    } catch (const std::exception& error) {
        std::fprintf(stderr,"%s\n",error.what());
        return 1;
    }
    return 0;
}
