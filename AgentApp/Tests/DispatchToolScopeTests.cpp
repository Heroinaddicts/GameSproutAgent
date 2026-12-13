#include "DispatchToolScope.h"
#include <cstdio>
#include <cstdlib>

namespace {
void check(bool ok, const char* reason) {
    if (!ok) { std::fprintf(stderr, "%s\n", reason); std::exit(1); }
}
}

int main() {
    DispatchToolScope scope;
    auto ordinary = scope.ResolveTarget("deliver", {});
    check(ordinary.number < 1 && ordinary.revision < 1, "ordinary turn inferred a ticket");
    check(scope.Check("create", -1, -1).isEmpty(), "ordinary session lost its create action");
    check(scope.Check("reopen", 18, 6).isEmpty(), "ordinary requester cannot report a signed defect");
    CollaborationRequest request;
    request.number = 18;
    request.history = {{3, 1, "deliver"}, {4, 1, "return"}, {5, 2, "deliver"}};
    scope.Bind({18, 2, "execute", "running", "execute-turn"}, {request});
    auto resolves = [&](const QString& action, const QJsonObject& arguments) {
        const auto target = scope.ResolveTarget(action, arguments);
        return scope.Check(action, target.number, target.revision).isEmpty();
    };
    check(resolves("deliver", {}) && resolves("deliver", {{"number",18}}) &&
          resolves("deliver", {{"revision",2}}), "host did not supply absent executor fields");
    check(!resolves("deliver", {{"number",19}}) && !resolves("deliver", {{"revision",3}}) &&
          !resolves("deliver", {{"number",QJsonValue::Null}}) &&
          !resolves("deliver", {{"revision","2"}}) && !resolves("deliver", {{"number",0}}),
          "explicit invalid or mismatched ticket fields were replaced");
    check(!resolves("sign", {}), "executor acquired review authority by omitting the ticket");
    check(scope.Check("deliver", 18, 2).isEmpty(), "assigned executor cannot deliver");
    check(scope.Check("create", -1, -1).isEmpty(), "executor cannot request a dependency");
    check(!scope.Check("deliver", 19, 2).isEmpty(), "executor can deliver another request");
    check(!scope.Check("deliver", 18, 4).isEmpty(), "old executor can take a new revision");
    for (auto action : {"create", "accept", "ack", "sign", "return", "reopen", "withdraw"}) {
        check(!scope.Check(action, 18, 2).isEmpty(), "executor can change work outside its assignment");
    }
    scope.Bind({18, 5, "review", "running", "review-turn"}, {request});
    check(!resolves("sign", {}) && resolves("return", {}) && !resolves("deliver", {}),
          "host-bound review bypassed snapshot or role checks");
    check(!scope.Check("create", -1, -1).isEmpty(), "reviewer can create an unrelated dependency");
    check(scope.expectedDelivery == 2, "wrong revision-to-delivery binding");
    check(!scope.Check("sign", 18, 5).isEmpty(), "unread delivery can be signed");
    scope.ObserveDelivery(17, 2);
    scope.ObserveDelivery(18, 1);
    check(!scope.Check("sign", 18, 5).isEmpty(), "wrong work or old snapshot unlocked signing");
    scope.ObserveDelivery(18, 2);
    scope.ObserveDelivery(17, 1);
    check(resolves("sign", {}) && !resolves("sign", {{"revision",3}}),
          "verified reviewer could not sign the bound ticket or signed a stale revision");
    check(scope.Check("sign", 18, 5).isEmpty(), "verified delivery cannot be signed after consulting related work");
    request.status = "delivered";
    request.deliveryVersion = 2;
    request.history.last().paths = {"first.go","second.go"};
    check(!scope.CheckEvidence(request).isEmpty(), "file list stood in for content inspection");
    scope.ObserveDelivery(18,1,"second.go");
    scope.ObserveDelivery(17,2,"second.go");
    scope.ObserveDelivery(18,2,"first.go");
    check(scope.CheckEvidence(request).contains("second.go"), "cross-version or cross-ticket file admitted");
    scope.ObserveDelivery(18,2,"second.go");
    check(scope.CheckEvidence(request).isEmpty(), "all current attachments inspected");
    check(scope.Check("return", 18, 5).isEmpty(), "reviewer cannot return the assigned revision");
    for (auto action : {"create", "accept", "ack", "deliver", "reopen", "withdraw"}) {
        check(!scope.Check(action, 18, 5).isEmpty(), "reviewer can mutate work outside its role");
    }
    check(!scope.Check("sign", 19, 5).isEmpty() && !scope.Check("return", 19, 5).isEmpty(), "reviewer can change another ticket");
    check(!scope.Check("reopen", 19, 6).isEmpty(), "reviewer can reopen a signed sibling");
    scope.Bind({18, 3, "review", "running", "old-turn"}, {request});
    scope.ObserveDelivery(18, 2);
    check(!scope.Check("sign", 18, 5).isEmpty() && !scope.Check("sign", 18, 3).isEmpty(), "R1 reviewer can approve R2");
    return 0;
}
