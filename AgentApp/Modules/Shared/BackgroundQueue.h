#pragma once

#include <QObject>
#include <QThreadPool>
#include <memory>
#include <utility>

namespace AgentApp {
// One serial worker per owner. Only detached inputs enter work(); callbacks
// (including the captured plugin functions) are delivered/destroyed on the owner.
class BackgroundQueue {
public:
    BackgroundQueue() { pool_.setMaxThreadCount(1); }
    ~BackgroundQueue() { Close(); }
    BackgroundQueue(const BackgroundQueue&) = delete;
    BackgroundQueue& operator=(const BackgroundQueue&) = delete;

    template<class Work, class Reply>
    void Post(Work work, Reply reply) {
        if (!receiver_) receiver_ = std::make_unique<QObject>();
        pool_.start([target=receiver_.get(), work=std::move(work), reply=std::move(reply)]() mutable {
            auto output = work();
            QMetaObject::invokeMethod(target, [reply=std::move(reply), output=std::move(output)]() mutable {
                reply(std::move(output));
            }, Qt::QueuedConnection);
        });
    }
    void Close() {
        pool_.clear(); // Pending plans and previews have no consumer after release.
        pool_.waitForDone();
        // Qt drops pending callbacks without calling into already released plugins.
        receiver_.reset();
    }

private:
    QThreadPool pool_;
    std::unique_ptr<QObject> receiver_;
};
}
