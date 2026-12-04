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
    check(scope.Check("create", -1, -1).isEmpty(), "ordinary session lost its create action");
    CollaborationRequest request;
    request.number = 18;
    request.history = {{3, 1, "deliver"}, {4, 1, "return"}, {5, 2, "deliver"}};
    scope.Bind({18, 2, "execute", "running", "execute-turn"}, {request});
    check(scope.Check("deliver", 18, 2).isEmpty(), "assigned executor cannot deliver");
    check(!scope.Check("deliver", 19, 2).isEmpty(), "executor can deliver another request");
    check(!scope.Check("deliver", 18, 4).isEmpty(), "old executor can take a new revision");
    for (auto action : {"create", "accept", "ack", "sign", "return", "withdraw"}) {
        check(!scope.Check(action, 18, 2).isEmpty(), "executor can change work outside its assignment");
    }
    scope.Bind({18, 5, "review", "running", "review-turn"}, {request});
    check(scope.expectedDelivery == 2, "wrong revision-to-delivery binding");
    check(!scope.Check("sign", 18, 5).isEmpty(), "unread delivery can be signed");
    scope.ObserveDelivery(17, 2);
    scope.ObserveDelivery(18, 1);
    check(!scope.Check("sign", 18, 5).isEmpty(), "wrong work or old snapshot unlocked signing");
    scope.ObserveDelivery(18, 2);
    scope.ObserveDelivery(17, 1);
    check(scope.Check("sign", 18, 5).isEmpty(), "verified delivery cannot be signed after consulting related work");
    check(scope.Check("return", 18, 5).isEmpty(), "reviewer cannot return the assigned revision");
    for (auto action : {"create", "accept", "ack", "deliver", "withdraw"}) {
        check(!scope.Check(action, 18, 5).isEmpty(), "reviewer can mutate work outside its role");
    }
    check(!scope.Check("sign", 19, 5).isEmpty() && !scope.Check("return", 19, 5).isEmpty(), "reviewer can change another ticket");
    scope.Bind({18, 3, "review", "running", "old-turn"}, {request});
    scope.ObserveDelivery(18, 2);
    check(!scope.Check("sign", 18, 5).isEmpty() && !scope.Check("sign", 18, 3).isEmpty(), "R1 reviewer can approve R2");
    return 0;
}
