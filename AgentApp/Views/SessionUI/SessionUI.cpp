#include "SessionUI.h"
#include "ICodexAdapterModule.h"
#include "ICollaborationUI.h"
#include <QTimer>
#include <QScrollBar>
#include "IProjectModule.h"
#include "IProjectExecutionModule.h"
#include "ModelProfileChoice.h"
#include "ProjectToolPresentation.h"
#include "CommandPresentation.h"
#include "AgentPresentation.h"
#include "SessionDirectoryPresentation.h"
#include "SessionErrorText.h"
#include "CollaborationPresentation.h"
#include "WorkflowPresentation.h"
#include "DeliveryReportDialog.h"
#include "ReplyDocumentActions.h"
#include "ReplyDocuments.h"
#include "../../Modules/Shared/DeliveryContract.h"
#include "../../Modules/Shared/ProjectOutputPath.h"
#include "../../Modules/Shared/SessionActivity.h"
#include "../../Modules/Shared/SessionDirectories.h"
#include "ReaAnalysisDialog.h"
#include "SkillSuggestions.h"
#include "InputComposition.h"
#include "IReaPreview.h"
#include "IChangeSetModule.h"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QActionGroup>
#include <QClipboard>
#include <QDialog>
#include <QScopedValueRollback>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QMenu>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QStyle>
#include <QTextCursor>
#include <algorithm>
#include <utility>

namespace {
QString failureSummary(const QString& message) {
    if (message.contains("reasoning_text") && message.contains("must be passed back"))
        return QStringLiteral("上次请求缺少工具调用前的推理记录，模型服务拒绝了请求。");
    return message;
}

// A display label only. The attachment action always opens the immutable
// snapshot, even after a folder move or a different file taking the same name.
QHash<QString, QString> deliveryOutputPaths(const QString& owner, qint64 number, int revision,
                                           const QList<ChangeSetFile>& files, const QList<ProjectToolRecord>& records) {
    QHash<QString, QString> hashes, paths;
    for (const auto& file : files)
        if (file.sha256.size() == 64 && !DeliveryContract::outputFile(file.path).isEmpty())
            hashes.insert(file.path, file.sha256);
    for (const auto& record : records) {
        const auto& call = record.call;
        if (record.status != "completed" || call.sessionId != owner || call.ticketNumber != number ||
            call.ticketRevision != revision || call.name != "ticket_create_file" || call.outputDirectory.isEmpty() ||
            call.outputDriveIdentity.isNull() || call.verificationOnly) continue;
        const auto key = call.arguments.value("path").toString();
        if (!hashes.contains(key)) continue;
        const auto receipt = QJsonDocument::fromJson(record.summary.toUtf8()).object();
        if (receipt["ok"] == false || receipt["staged"].toBool() || receipt["path"] != key ||
            receipt["version"] != hashes.value(key)) continue;
        const auto path = QDir::fromNativeSeparators(receipt["output_path"].toString());
        if (!IsLocalReplyDocument(path) || path != QDir(call.outputDirectory).filePath(DeliveryContract::outputFile(key))) continue;
        if (!paths.contains(key)) paths.insert(key, path);
        else if (paths.value(key) != path) paths[key].clear();
    }
    return paths;
}

}

bool SessionUI::Initialize(AgentApp::AgentViewApi* api) {
    history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
    if (!history_) return false;
    dispatchReceipts_ = api->GetAgentModule<ISessionDispatchReceipts>("SessionModule");
    dispatchRecovery_ = api->GetAgentModule<ISessionDispatchRecovery>("SessionModule");
    if (!AgentGetModule(api, budgets_, ContextBudgetModule)) return false;
    if (!AgentGetModule(api, approvals_, ApprovalModule) || !AgentGetModule(api, runs_, AgentRunModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule)) return false;
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tools_, ToolRunModule)) return false;
    models_ = api->GetAgentModule<IModelSettings>("ProjectModule");
    execution_ = api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    ui_.conversationLayout->setContentsMargins(32,19,30,14);
    ui_.conversationLayout->setSpacing(9);
    conversationCrumb_=new QLabel;
    conversationCrumb_->setObjectName("muted");conversationCrumb_->setTextFormat(Qt::PlainText);
    ui_.conversationLayout->insertWidget(0,conversationCrumb_);
    auto* tabs=new QHBoxLayout;
    auto* chat=new QLabel(QStringLiteral("会话对话"));chat->setObjectName("badge");
    auto* map=new QPushButton(QStringLiteral("会话关系图"));map->setIcon(QIcon(":/workbench/branch.svg"));
    reaAnalysisButton_ = new QPushButton(QIcon(":/workbench/cpu.svg"), QStringLiteral("REA 分析"));
    reaAnalysisButton_->setObjectName("reaAnalysisButton");
    reaAnalysisButton_->setToolTip(QStringLiteral("本地只读分析项目中的二进制文件，无需模型。也可将请求插入草稿。"));
    reaAnalysisButton_->setEnabled(false);
    tabs->addWidget(chat);tabs->addWidget(map);tabs->addWidget(reaAnalysisButton_);tabs->addStretch();
    QObject::connect(reaAnalysisButton_, &QPushButton::clicked, panel_, [this] { OpenReaAnalysis(); });
    sessionWorkflow_=new QLabel;
    sessionWorkflow_->setObjectName("sessionWorkflow");
    sessionWorkflow_->setAccessibleName(QStringLiteral("当前会话的自动工作流"));
    sessionWorkflow_->setTextFormat(Qt::PlainText);
    sessionWorkflow_->setWordWrap(true);
    sessionWorkflow_->hide();
    tabs->addWidget(sessionWorkflow_);
    ui_.conversationLayout->insertLayout(ui_.conversationLayout->indexOf(ui_.messageHistory),tabs);
    auto* pages=new QHBoxLayout;
    historyNotice_=new QLabel;
    historyNotice_->setObjectName("conversationHistoryNotice");
    historyNotice_->setTextFormat(Qt::PlainText);
    historyNotice_->setWordWrap(true);
    historyNotice_->hide();
    pages->addWidget(historyNotice_,1);
    const auto pageButton=[this,pages](const char* name,const QString& text) {
        auto* button=new QPushButton(text);
        button->setObjectName(name);
        button->hide();
        pages->addWidget(button);
        QObject::connect(button,&QPushButton::clicked,panel_,[this,button] { ChangeTranscriptPage(button); });
        return button;
    };
    olderRequests_=pageButton("conversationOlder",QStringLiteral("更早对话"));
    newerRequests_=pageButton("conversationNewer",QStringLiteral("较新对话"));
    // Use an existing header row. Showing this action must not shrink the
    // transcript and change the very scrollbar range that drives it.
    const int titleIndex=ui_.conversationLayout->indexOf(ui_.sessionTitle);
    auto* titleRow=new QHBoxLayout;
    ui_.conversationLayout->removeWidget(ui_.sessionTitle);
    titleRow->addWidget(ui_.sessionTitle,1);
    latestRequests_=new QPushButton(QStringLiteral("回到最新"));
    latestRequests_->setObjectName("conversationLatest");
    latestRequests_->hide();
    titleRow->addWidget(latestRequests_);
    ui_.conversationLayout->insertLayout(titleIndex,titleRow);
    QObject::connect(latestRequests_,&QPushButton::clicked,panel_,[this] { ShowLatestConversation(); });
    ui_.messageHistory->onLatestPage=[this] { return requestPage_==0; };
    ui_.messageHistory->followChanged=[this](bool follow) {
        if (follow) ui_.messageHistory->ResumeLiveProgress();
        latestRequests_->setVisible(requestPage_>0 || !follow);
    };
    ui_.conversationLayout->insertLayout(ui_.conversationLayout->indexOf(ui_.messageHistory),pages);
    QObject::connect(map,&QPushButton::clicked,panel_,[this]{ShowBoard(true);});
    if (auto* skills = api->GetAgentModule<INativeSkills>("CodexAdapterModule")) {
        skillSuggestions_ = new SkillSuggestions(panel_, ui_.messageInput, *skills);
    }
    composition_ = new InputComposition(ui_.messageInput);
    CreateApprovalMenu();
    QObject::connect(ui_.sessionModelProfile, &QComboBox::activated, panel_, [this](int index) {
        auto* box = ui_.sessionModelProfile;
        const auto owner = displayedSession_;
        if (!box->isEnabled() || stack_->currentWidget() != panel_ || owner.isEmpty() ||
            index < 0 || index >= box->count()) return;
        QString error;
        if (!sessions_->SetModelProfile(owner, box->itemData(index).toString(), error) && displayedSession_ == owner) {
            RefreshSelection();
            ui_.sessionStatus->setText(sessionErrorText(error));
            ui_.sessionStatus->show();
        }
    });
    ui_.budgetLabel->setSizePolicy(QSizePolicy::Maximum,QSizePolicy::Preferred);
    ui_.modelWindow->setSizePolicy(QSizePolicy::Maximum,QSizePolicy::Preferred);
    ui_.budgetLayout->setStretch(2,1);
    ui_.viewCommandButton->hide();
    ui_.continueTicketButton->hide();
    ui_.continueTurnButton->hide();
    ui_.continueTurnButton->setEnabled(false);
    QObject::connect(ui_.continueTurnButton, &QPushButton::pressed, panel_, [this] { pressedTurn_ = continueTurn_; });
    QObject::connect(ui_.continueTurnButton, &QPushButton::clicked, panel_, [this] { ContinueTurn(); });
    ui_.dispatchNotice->hide();
    stack_ = new QStackedWidget;
    refreshTimer_ = new QTimer(panel_);
    refreshTimer_->setSingleShot(true);
    QObject::connect(refreshTimer_, &QTimer::timeout, panel_, [this] { FlushVisiblePage(); });
    statusClock_ = new QTimer(panel_);
    statusClock_->setInterval(1000);
    QObject::connect(statusClock_, &QTimer::timeout, panel_, [this] { RefreshStatusTime(); });
    stack_->addWidget(panel_);
    nativePages_=api->GetAgentModule<ICodexHistoryPages>("CodexAdapterModule");
    tracePage_ = new TraceWorkspace(nativePages_, *approvals_);
    tracePage_->loadEarlier=[this](const QString& session,const QString& thread,HistoryDone done) {
        LoadHistoryPage(session,thread,std::move(done));
    };
    stack_->addWidget(tracePage_);
    auto* tree = api->GetAgentView<IWorkspaceTree>("HierarchyUI");
    detail_ = api->GetAgentView<IAgentTracePage>("AgentInspectorUI");
    tracePage_->chooseRound = [tree](const auto& ref){ if(tree) tree->SelectRound(ref); };
    ui_.messageHistory->openTrace = [this,tree](const AgentTraceRef& ref) {
        const auto project=projects_->ActiveProjectId();
        if (stack_->currentWidget()!=panel_ || loadingConversation_ || ref.sessionId!=displayedSession_ ||
            sessions_->ActiveSessionId(project)!=ref.sessionId || ref.parentThreadId!=transcriptThread_) return;
        const auto members=sessions_->Sessions(project);
        const bool bound=std::any_of(members.cbegin(),members.cend(),[&](const AgentSession& s) {
            return s.id==ref.sessionId && s.threadId==ref.parentThreadId;
        });
        // Resolve only the clicked turn. Never substitute the latest round.
        const auto turn=history_->FindTurn(ref);
        if (tree && bound && turn && turn->root==ref && !history_->DisplayTimeline(ref).isEmpty()) {
            tree->SelectRound(ref);
            if (stack_->currentWidget()==tracePage_ && inspecting_==ref) return;
        }
        historyNotice_->setText(QStringLiteral("本轮暂无可查看的执行记录。"));
        historyNotice_->show();
    };
    ui_.viewCommandButton->setToolTip(QStringLiteral("在主 Agent 的执行过程中查看本轮命令和结果"));
    QObject::connect(ui_.viewCommandButton, &QPushButton::clicked, panel_, [this,tree] {
        if (!tree || commandCallId_.isEmpty() || commandRef_.sessionId != displayedSession_ ||
            stack_->currentWidget() != panel_) return;
        const auto ref = commandRef_;
        const auto call = commandCallId_;
        if (sessions_->Conversation(ref.sessionId).lastTurnId != ref.parentTurnId) return;
        // Follow the current main agent, including turns with only restored command records.
        tree->SelectRound({ref.sessionId,{},{},{}});
        if (stack_->currentWidget() == tracePage_ && inspecting_ == ref) tracePage_->RevealCommand(call);
    });
    tracePage_->replay = [this](const auto& ref,qint64 cut){ if(detail_) detail_->Replay(ref,cut); };
    ui_.messageHistory->openReplyDocument = [this](const QString& path, const QString& action) {
        if (stack_->currentWidget()!=panel_ || displayedSession_.isEmpty()) return;
        const auto current = [this, panel=QPointer<QWidget>(panel_), epoch=selectionEpoch_, owner=displayedSession_,
                              project=projects_->ActiveProjectId(), request=++reportRequest_] {
            return panel && epoch==selectionEpoch_ && request==reportRequest_ && stack_->currentWidget()==panel.data() &&
                   owner==displayedSession_ && project==projects_->ActiveProjectId() &&
                   owner==sessions_->ActiveSessionId(project);
        };
        if (!current()) return;
        const auto active = projects_->ActiveProjectId();
        for (const auto& project : projects_->Projects()) {
            if (project.id != active) continue;
            HandleReplyDocument(panel_, project, path, action, summaries_, current);
            break;
        }
    };
    collaboration_ = api->GetAgentModule<ICollaborationModule>("CollaborationModule");
    changes_ = api->GetAgentModule<IChangeSetModule>("ChangeSetModule");
    if (collaboration_) {
        board_=new TicketBoard(*projects_,*sessions_,*collaboration_);
        stack_->addWidget(board_);
        auto* orders=api->GetAgentView<ICollaborationUI>("CollaborationUI");
        orders_=orders;
        auto* records=api->GetAgentView<IDispatchRecordUI>("CollaborationUI");
        ui_.messageHistory->openTicket=[this,records](qint64 number, const QString& turn){
            if (!records) return;
            // Opening a receipt can acknowledge it immediately. Its file preview
            // also pumps queued delivery updates while the modal card is open.
            const QScopedValueRollback reading(openingRecord_,true);
            records->OpenRecord(displayedSession_,number,turn);
            auto* card=qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!card) {
                if (conversationDirty_) QueueConversation();
                return;
            }
            if (recordDialog_==card) return;
            recordDialog_=card;
            QObject::connect(card,&QDialog::finished,panel_,[this] {
                if (conversationDirty_) QueueConversation();
            });
        };
        ui_.messageHistory->openReport=[this](const ConversationDelivery& delivery,const QString& path){
            OpenReport(delivery,path);
        };
        tracePage_->openTicket=[this,orders,tree](qint64 n){
            const auto actor=inspecting_;
            const auto project=projects_->ActiveProjectId();
            if(!tree || !orders) return;
            for(const auto& r:collaboration_->Requests(project,actor.sessionId))
                if(r.number==n && tree->OpenSession(project,actor.sessionId)) { orders->Inspect(actor.sessionId,n); break; }
        };
        board_->navigate=[this,orders,tree](const QString& project,const QString& session,qint64 number){
            if(!tree || !tree->OpenSession(project,session)) return;
            inspecting_={};
            stack_->setCurrentWidget(panel_);
            if(detail_) detail_->LeaveTrace();
            if (number && orders) orders->Inspect(session,number);
        };
        collaborationSub_=collaboration_->Subscribe([this](const QString& project,qint64 number){
            // Direct task verdicts can arrive just after the native final reply.
            if (!number) {
                if (project==projects_->ActiveProjectId()) {
                    RefreshWorkflow();
                    QueueConversation();
                }
                return;
            }
            if (project==projects_->ActiveProjectId()) {
                RefreshDeliveries();
                RefreshConversation(sessions_->Conversation(displayedSession_));
            }
            if (stack_->currentWidget()==board_) board_->Refresh();
            else if (stack_->currentWidget()==tracePage_ && project==projects_->ActiveProjectId()) RefreshTrace();
        });
    }
    auto* playback = api->GetAgentView<ICollaborationPlayback>("CollaborationUI");
    QObject::connect(stack_, &QStackedWidget::currentChanged, panel_, [this, playback] {
        ++reportRequest_;
        const bool composing = stack_->currentWidget() == panel_;
        if (!composing) {
            statusClock_->stop();
            pressedTurn_ = {};
            ui_.continueTurnButton->setEnabled(false);
            CancelConversationLoad();
            conversationDirty_=true;
        }
        if (stack_->currentWidget()!=tracePage_) tracePage_->Deactivate();
        if (!composing && reaDialog_) reaDialog_->reject();
        reaAnalysisButton_->setEnabled(composing && !displayedSession_.isEmpty());
        if (playback) playback->SetReplayActive(stack_->currentWidget() == tracePage_);
        if (boardListener_) boardListener_(stack_->currentWidget() == board_);
        if (stack_->currentWidget()==panel_ && conversationDirty_ &&
            displayedSession_==sessions_->ActiveSessionId(projects_->ActiveProjectId())) RefreshSelection();
    });
    traceSubscription_ = history_->SubscribeTrace([this](const AgentTraceRef& ref) {
        tracePage_->Invalidate(ref);
        if (ref.sessionId==inspecting_.sessionId && ref.parentThreadId==inspecting_.parentThreadId &&
            (ref == inspecting_ || ref.taskId.isEmpty()) && stack_->currentWidget()==tracePage_) {
            traceDirty_=true;
            if (!refreshTimer_->isActive()) refreshTimer_->start(120);
        }
        if (ref.sessionId!=displayedSession_ || !ref.taskId.isEmpty()) return;
        ui_.messageHistory->InvalidateThinking(ref);
        QueueConversation();
    });
    mounted_ = api->SetCentralPage("SessionUI", stack_);
    if (!mounted_) return false;
    ui_.unsentSelector->hide();
    ui_.recoverUnsentButton->hide();
    ui_.discardDraftButton->hide();
    ui_.draftSkillWarning->hide();
    QObject::connect(ui_.recoverUnsentButton, &QPushButton::pressed, panel_, [this] {
        pressedDraftId_ = ui_.unsentSelector->currentData().toString();
    });
    QObject::connect(ui_.recoverUnsentButton, &QPushButton::clicked, panel_, [this] {
        if (std::exchange(pressedDraftId_, {}) == ui_.unsentSelector->currentData().toString()) RecoverUnsent();
    });
    QObject::connect(ui_.discardDraftButton, &QPushButton::pressed, panel_, [this] {
        pressedDiscardId_ = editingDrafts_.value(displayedSession_).id;
    });
    QObject::connect(ui_.discardDraftButton, &QPushButton::clicked, panel_, [this] {
        if (std::exchange(pressedDiscardId_, {}) == editingDrafts_.value(displayedSession_).id)
            DiscardRecoveredDraft();
    });
    QObject::connect(ui_.messageInput, &QPlainTextEdit::textChanged, panel_, [this] {
        // Editing the composer is not permission to delete its durable source.
        if (ui_.messageInput->document()->isEmpty() && editingDrafts_.remove(displayedSession_))
            RefreshUnsentList(sessions_->Conversation(displayedSession_).drafts);
        UpdateComposerActions();
    });
    // A worker can finish or block between mouse press and release. Do not
    // turn a retry into a new message, or resume a replacement ticket.
    const auto sendTarget = [this] { return duplicateDraft_ ? shownDispatch_.work : AgentCollaborationWork{}; };
    QObject::connect(ui_.sendButton, &QPushButton::pressed, panel_, [this, sendTarget] { pressedDispatch_ = sendTarget(); });
    QObject::connect(ui_.sendButton, &QPushButton::clicked, panel_, [this, sendTarget] {
        if (std::exchange(pressedDispatch_, std::nullopt) == sendTarget()) Send();
    });
    QObject::connect(ui_.interruptButton, &QPushButton::clicked, panel_, [this] { Interrupt(); });
    auto* submit = new QAction(panel_);
    submit->setShortcuts({QKeySequence(Qt::CTRL | Qt::Key_Return), QKeySequence(Qt::CTRL | Qt::Key_Enter)});
    submit->setAutoRepeat(false);
    ui_.messageInput->setPlaceholderText((skillSuggestions_ ? QStringLiteral("输入消息，按 $ 选择技能")
                                                           : QStringLiteral("向当前会话发送消息…")) +
        QStringLiteral("    %1 发送").arg(submit->shortcut().toString(QKeySequence::NativeText)));
    submit->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    ui_.messageInput->addAction(submit);
    QObject::connect(submit, &QAction::triggered, panel_, [this] {
        if (ui_.sendButton->isEnabled()) Send();
    });
    return true;
}

bool SessionUI::Launch(AgentApp::AgentViewApi*) {
    ReloadModelProfiles();
    if (models_) {
        modelSubscription_ = models_->SubscribeModelSettings([this] {
            ReloadModelProfiles();
            RefreshSelection();
        });
        if (!modelSubscription_) return false;
    }
    QObject::connect(ui_.dispatchChoice, &QComboBox::activated, panel_, [this](int index) {
        chosenTicket_ = ui_.dispatchChoice->itemData(index).toLongLong();
        UpdateComposerActions();
    });
    QObject::connect(ui_.resumePeerButton, &QPushButton::pressed, panel_, [this] { pressedDispatch_ = shownDispatch_.work; });
    QObject::connect(ui_.resumePeerButton, &QPushButton::clicked, panel_, [this] {
        if (std::exchange(pressedDispatch_, std::nullopt) == shownDispatch_.work) ResumeOutgoing();
    });
    QObject::connect(ui_.blockedPeerButton, &QPushButton::clicked, panel_, [this] {
        const auto peer = shownDispatch_.owner;
        QString error;
        if (!peer.isEmpty() && !sessions_->SelectSession(projects_->ActiveProjectId(), peer, error)) {
            ui_.sessionStatus->setText(sessionErrorText(error));
            ui_.sessionStatus->show();
        }
    });
    QObject::connect(ui_.continueTicketButton, &QPushButton::pressed, panel_, [this] { pressedDispatch_ = recoverable_; });
    QObject::connect(ui_.continueTicketButton, &QPushButton::clicked, panel_, [this] {
        if (std::exchange(pressedDispatch_, std::nullopt) != recoverable_) return;
        if (!dispatchRecovery_ || !recoverable_.number || stack_->currentWidget()!=panel_) return;
        const auto owner = displayedSession_;
        const auto expected = recoverable_;
        ui_.continueTicketButton->setEnabled(false);
        QString error;
        const auto epoch=selectionEpoch_;
        const bool accepted=dispatchRecovery_->ContinueDispatch(owner, expected, error);
        if (epoch!=selectionEpoch_ || owner!=displayedSession_) return;
        if (accepted) ShowLatestConversation();
        else {
            RefreshConversation(sessions_->Conversation(owner));
            ui_.sessionStatus->setText(sessionErrorText(error));
            ui_.sessionStatus->show();
        }
    });
    runSubscription_ = runs_->Subscribe([this](const QString& id) {
        if (id == displayedSession_) QueueConversation();
    });
    budgetSubscription_ = budgets_->Subscribe([this](const QString& id) {
        if (id != displayedSession_) return;
        if (stack_->currentWidget()==panel_) RefreshBudget();
        else conversationDirty_=true;
    });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) {
        if (id != displayedSession_) return;
        commandsDirty_=true;
        tracePage_->InvalidateCommands();
        // Output deltas update the approval record without appending trace events.
        if (id == inspecting_.sessionId && stack_->currentWidget() == tracePage_) {
            traceDirty_ = true;
            if (!refreshTimer_->isActive()) refreshTimer_->start(120);
        }
        QueueConversation();
    });
    if (!approvalSubscription_) return false;
    toolSubscription_ = tools_->Subscribe([this](const QString& id) {
        if (displayedSession_ == id) {
            toolsDirty_=true;
            QueueConversation();
        }
    });
    projectSubscription_ = projects_->Subscribe([this] { RefreshSelection(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (stack_->currentWidget()==tracePage_ && (id.isEmpty() || id==inspecting_.sessionId))
            tracePage_->RefreshAvailability();
        if (id.isEmpty()) {
            RefreshSelection();
            return;
        }
        const auto state = sessions_->Conversation(id);
        if (state.busy && !state.canInterrupt && !state.stopping) {
            if (!waitingSince_.contains(id)) waitingSince_.insert(id,QDateTime::currentMSecsSinceEpoch());
        } else waitingSince_.remove(id);
        if (board_ && stack_->currentWidget()==board_) board_->WorkChanged(id, state.busy);
        if (id == displayedSession_) {
            // Start, cancellation and completion must change composer controls immediately.
            if (stack_->currentWidget()!=panel_) conversationDirty_=true;
            else if (state.busy && !canSend_ && ui_.interruptButton->isEnabled()==
                     (state.canInterrupt || state.executionPhase=="queued")) QueueConversation();
            else if (state.busy) RefreshConversation(state);
            else RefreshSelection();
        } else if (displayedRole_ == AgentContextRole::ProjectLead) {
            // A worker may be processing a different ticket from the one selected
            // in the notice. Invalidate on transitions, not every output delta.
            if (state.busy) {
                bool knownOwner = false;
                for (const auto& order : std::as_const(outgoing_)) {
                    if (order.owner != id) continue;
                    if (order.work.phase == "running") return;
                    knownOwner = true;
                }
                if (!knownOwner) return;
            }
            outgoingDirty_ = true;
            const auto active = sessions_->Conversation(displayedSession_);
            if (active.busy) QueueConversation();
            else RefreshConversation(active);
        }
    });
    RefreshSelection();
    return projectSubscription_ && sessionSubscription_ && toolSubscription_ && runSubscription_;
}

void SessionUI::QueueConversation() {
    conversationDirty_=true;
    if (stack_->currentWidget()==panel_ && !refreshTimer_->isActive()) refreshTimer_->start(45);
}

void SessionUI::FlushVisiblePage() {
    if (stack_->currentWidget()==tracePage_ && traceDirty_) RefreshTrace();
    else if (stack_->currentWidget()==panel_ && conversationDirty_)
        RefreshConversation(sessions_->Conversation(displayedSession_));
}

void SessionUI::RefreshSelection() {
    outgoingDirty_ = true;
    const auto projectId = projects_->ActiveProjectId();
    const auto active = sessions_->ActiveSessionId(projectId);
    if (reaDialog_ && (reaDialog_->projectId()!=projectId || displayedSession_!=active)) reaDialog_->reject();
    if (displayedSession_ != active) {
        pressedDraftId_.clear();
        pressedDiscardId_.clear();
        composition_->reset();
        continueTurn_ = pressedTurn_ = {};
        pressedDispatch_.reset();
        if (skillSuggestions_) skillSuggestions_->SetOwner({});
        ++selectionEpoch_;
        ++reportRequest_;
        LeaveTrace();
        ui_.sessionModelProfile->hidePopup();
        ui_.approvalModeButton->menu()->hide();
        if (!displayedSession_.isEmpty()) {
            const auto draft = ui_.messageInput->toPlainText();
            if (draft.isEmpty()) drafts_.remove(displayedSession_);
            else drafts_.insert(displayedSession_, draft);
        }
        displayedSession_ = active;
        CancelConversationLoad();
        requestStarts_.clear();
        requestPage_=0;
        deferredSummaries_.clear();
        chosenTicket_ = 0;
        shownDispatch_ = {};
        outgoing_.clear();
        blockedTickets_.clear();
        deliveries_.clear();
        RefreshDeliveries();
        RefreshActiveTools();
        commandsDirty_=true;
        toolsDirty_=false;
        ui_.messageInput->setPlainText(drafts_.value(active));
        ui_.messageInput->moveCursor(QTextCursor::End);
        ui_.unsentSelector->clear();
    } else if (board_ && stack_->currentWidget() == board_) {
        // Project settings and roster notifications can change admission
        // without a new ticket revision or a different active session.
        board_->Refresh();
    }
    QString title = QStringLiteral("对话");
    QString scope;
    QString modelId;
    auto mode = AgentApprovalMode::Ask;
    for (const auto& session : sessions_->Sessions(projectId)) {
        if (session.id == active) {
            if (skillSuggestions_) skillSuggestions_->SetOwner(session);
            title = session.name;
            displayedRole_ = session.parentSessionId.isEmpty() ? AgentContextRole::ProjectLead : AgentContextRole::ComponentLead;
            scope = QStringLiteral("职责：%1　%2").arg(session.responsibility, SessionDirectoryPresentation::details(session));
            mode = session.approvalMode;
            modelId = session.modelProfileId;
            break;
        }
    }
    QString projectName;
    QStringList extraPaths;
    projectRoot_.clear();
    for (const auto& p : projects_->Projects()) if (p.id==projectId) {
        projectName=p.name;
        projectRoot_=p.path;
        if (!scope.isEmpty() && displayedRole_ == AgentContextRole::ProjectLead) {
            for (const auto& path : p.additionalDirectories) extraPaths.append(QDir::toNativeSeparators(path));
            if (!extraPaths.isEmpty()) scope += QStringLiteral("　附加工作目录 %1 个").arg(extraPaths.size());
        }
        break;
    }
    conversationCrumb_->setText(projectName.isEmpty()?QStringLiteral("工作台"):projectName+QStringLiteral("    ›    会话工作台"));
    ui_.sessionTitle->setText(title);
    ui_.sessionScope->setText(scope);
    ui_.sessionScope->setToolTip(extraPaths.join('\n').toHtmlEscaped());
    ui_.sessionScope->setVisible(!scope.isEmpty());
    ShowApprovalMode(mode);
    ShowModelProfile(modelId);
    RefreshBudget();
    RefreshWorkflow();
    const auto state = active.isEmpty() ? AgentConversation{} : sessions_->Conversation(active);
    RefreshConversation(state);
}

void SessionUI::RefreshWorkflow() {
    const auto* workflows = dynamic_cast<const ISessionWorkflow*>(collaboration_);
    const auto state = workflows && !displayedSession_.isEmpty() &&
                       displayedSession_ == sessions_->ActiveSessionId(projects_->ActiveProjectId())
                       ? workflows->SessionProgress(displayedSession_) : QJsonObject{};
    const auto mode = state["mode"].toString(), stage = state["stage"].toString();
    if (mode != "debug" && mode != "change" && mode != "spec" && mode != "explore") {
        sessionWorkflow_->hide();
        sessionWorkflow_->clear();
        sessionWorkflow_->setToolTip({});
        return;
    }
    const auto proof = state["build"].toObject();
    const auto proofId = proof["callId"].toString();
    const bool completed = state["completed"].toBool();
    QStringList label{WorkflowPresentation::modeName(mode)}, reasons;
    if (stage == "escalated") {
        label << QStringLiteral("已暂停，等待复核");
        reasons << QStringLiteral("三次修复后仍未通过验证，需要复核修复方案。");
    } else if (completed || stage == "ready") {
        if (!proofId.isEmpty())
            label << (proof["mode"] == "test" ? QStringLiteral("测试通过") : QStringLiteral("构建通过"));
        if (completed) label << QStringLiteral("本流程已完成");
        else if (proofId.isEmpty()) label << WorkflowPresentation::stageName(stage);
    } else {
        const auto step = WorkflowPresentation::stageName(stage);
        if (!step.isEmpty()) label << step;
        if (stage == "verify" || stage == "retest" || stage == "build") label << QStringLiteral("待验证");
        reasons = WorkflowPresentation::pending(state);
    }
    const auto reason = state["reason"].toString();
    if (!reason.isEmpty()) reasons << reason;
    const auto failure = state["failure"].toObject();
    if (!completed && stage != "ready" && failure.contains("exit_code"))
        reasons << QStringLiteral("上次%1失败，退出码 %2").arg(failure["mode"] == "test" ? QStringLiteral("测试") : QStringLiteral("构建"))
                   .arg(failure["exit_code"].toInt());
    if (!proofId.isEmpty()) reasons << QStringLiteral("验证调用编号  ") + proofId;
    const auto text = label.join(QStringLiteral(" · "));
    reasons.prepend(text);
    sessionWorkflow_->setText(text);
    sessionWorkflow_->setToolTip(QStringLiteral("<qt>%1</qt>").arg(reasons.join('\n').toHtmlEscaped().replace('\n', "<br>")));
    sessionWorkflow_->show();
}

void SessionUI::ReloadModelProfiles() {
    ModelProfileChoice::populate(ui_.sessionModelProfile, models_);
}

void SessionUI::ShowModelProfile(const QString& id) {
    auto* box = ui_.sessionModelProfile;
    ModelProfileChoice::select(box, id);
    const int index = box->currentIndex();
    const auto issue = box->itemData(index, Qt::ToolTipRole).toString();
    ui_.sessionModelHint->setText(issue.isEmpty() ? QStringLiteral("下一轮生效") : QStringLiteral("请重新选择"));
    const auto tip = issue.isEmpty() ? box->itemText(index) : issue;
    box->setToolTip(QStringLiteral("<qt>%1</qt>").arg(tip.toHtmlEscaped()));
}

bool SessionUI::CanChangeModel(const AgentConversation& state, const QList<AgentCollaborationWork>& ownedWork) const {
    if (!models_ || displayedSession_.isEmpty() || state.busy || !state.executionPhase.isEmpty()) return false;
    // A child can hold the execution slot while its owning session is waiting.
    if (execution_) {
        for (const auto& work : execution_->Work(projects_->ActiveProjectId()))
            if (work.owner == displayedSession_) return false;
    }
    for (const auto& job : ownedWork)
        if (job.phase != "blocked") return false;
    return true;
}

void SessionUI::RefreshBudget() {
    const bool selected = !displayedSession_.isEmpty();
    ui_.budgetLabel->setVisible(selected);
    ui_.modelWindow->setVisible(selected);
    ui_.contextUsage->setVisible(selected);
    if (!selected) return;
    const auto profileId = ui_.sessionModelProfile->currentData().toString();
    AgentModelProfile profile;
    QString error;
    if (!models_ || !models_->ResolveModelProfile(profileId, profile, error)) {
        ui_.modelWindow->setText(QStringLiteral("模型不可用"));
        ui_.contextUsage->setText(sessionErrorText(error));
        ui_.contextUsage->setToolTip({});
        return;
    }
    const auto s = budgets_->Snapshot(displayedSession_, displayedRole_, &profileId);
    const int tokens = s.effectiveTokens;
    const auto windowText = [](int n) {
        if (n == 1048576) return QStringLiteral("1M");
        if (n % 1024 == 0) return QStringLiteral("%1K").arg(n/1024);
        return QStringLiteral("%1 tokens").arg(n);
    };
    ui_.modelWindow->setText(tokens ? windowText(tokens) : QStringLiteral("等待服务确认"));
    ui_.modelWindow->setToolTip(QStringLiteral("跟随模型配置 · %1").arg(profile.name));
    QString text = tokens ? QStringLiteral("%1 tokens · 输出预留 %2").arg(tokens).arg(s.reserveTokens) : QString{};
    if (s.usesFallbackCapacity) text += QStringLiteral(" · 服务未声明窗口，使用默认预算");
    if (!tokens && profile.EffectiveContextWindow() > 0)
        text = QStringLiteral("模型配置 %1 tokens").arg(profile.EffectiveContextWindow());
    if (s.requests) text += QStringLiteral(" · ") + AgentPresentation::budgetUsage(s);
    const auto decision = s.lastRejected ? sessionErrorText(s.lastDecision) : s.lastDecision;
    if (s.lastRejected && !decision.isEmpty()) text += QStringLiteral(" · ") + decision;
    const auto task = AgentPresentation::taskUsage(s.taskUsage);
    if (!task.isEmpty()) text += (text.isEmpty() ? QString{} : QStringLiteral("\n")) + task;
    ui_.contextUsage->setText(text);
    const auto note = AgentPresentation::taskUsageNote(s.taskUsage);
    ui_.contextUsage->setToolTip((decision + "\n" + note).trimmed().toHtmlEscaped());
}

void SessionUI::RefreshDeliveries() {
    outgoingDirty_ = true;
    const auto previous=std::move(deliveries_);
    QHash<qint64,const ConversationDelivery*> byNumber;
    for (const auto& delivery : previous) byNumber.insert(delivery.number,&delivery);
    const auto deferred=std::move(deferredSummaries_);
    deferredSummaries_.clear();
    deliveries_.clear();
    deliveriesByTurn_.clear();
    conversationOrders_.clear();
    ticketNumbers_.clear();
    const auto project=projects_->ActiveProjectId();
    if (!collaboration_ || displayedSession_.isEmpty()) return;
    conversationOrders_=collaboration_->Requests(project,displayedSession_);
    for (const auto& order : std::as_const(conversationOrders_)) {
        ticketNumbers_.insert(order.number);
        if (order.requesterId!=displayedSession_ || order.origin.turnId.isEmpty() || order.origin.threadId.isEmpty()) continue;
        ConversationDelivery result{order.number,order.deliveryVersion,order.origin.threadId,order.origin.turnId,order.title,order.status};
        result.workflow = WorkflowPresentation::progress(order);
        const auto submitted=std::find_if(order.history.crbegin(),order.history.crend(),[](const auto& e){return e.action=="deliver";});
        if (submitted!=order.history.crend()) {
            result.snapshot=submitted->snapshotId;
            result.paths=submitted->paths;
            if (submitted->actorId == order.responderId && submitted->revision > 1 && DeliveryContract::hasOutput(result.paths)) {
                result.outputOwner = order.responderId;
                result.executionRevision = submitted->revision - 1;
            }
            if (result.paths.isEmpty()) result.inlineNote=submitted->note;
            const auto* cached=byNumber.value(result.number);
            if (cached && cached->version==result.version && cached->snapshot==result.snapshot) {
                result.summary=cached->summary;
                if (deferred.contains(result.number)) deferredSummaries_.insert(result.number,submitted->note);
            }
            else {
                const bool hasReport=std::any_of(result.paths.cbegin(),result.paths.cend(),[](const QString& path){
                    return path.endsWith(".md",Qt::CaseInsensitive) || path.endsWith(".markdown",Qt::CaseInsensitive);
                });
                result.summary=SummarizeDelivery(submitted->note,{});
                if (changes_ && (hasReport || !result.outputOwner.isEmpty()))
                    deferredSummaries_.insert(result.number,submitted->note);
            }
        }
        deliveries_.append(std::move(result));
    }
    std::sort(deliveries_.begin(),deliveries_.end(),[](const auto& a,const auto& b){ return a.number<b.number; });
    for (qsizetype i=0;i<deliveries_.size();++i) {
        const auto& row=deliveries_.at(i);
        deliveriesByTurn_[{row.thread,row.turn}].append(i);
    }
}

void SessionUI::ReadSummary(const QString& project, const ConversationDelivery& delivery, const QString& note) {
    const auto current=[this, panel=QPointer<QWidget>(panel_), project, epoch=selectionEpoch_, owner=displayedSession_] {
        return panel && epoch==selectionEpoch_ && owner==displayedSession_ && project==projects_->ActiveProjectId();
    };
    const auto publish=[this,current,number=delivery.number,version=delivery.version,snapshot=delivery.snapshot](
            const DeliverySummary& summary) {
        if (!current()) return;
        for (auto& row : deliveries_) {
            if (row.number!=number || row.version!=version || row.snapshot!=snapshot) continue;
            if (row.summary!=summary) {
                row.summary=summary;
                QueueConversation();
            }
            return;
        }
    };
    changes_->ReadAsync(project,delivery.snapshot,[this,current,note,publish,owner=delivery.outputOwner,
        number=delivery.number,revision=delivery.executionRevision](const auto& files,const auto& error) {
        if (!current() || !error.isEmpty()) return;
        if (owner.isEmpty()) {
            summaries_.Post([note,files] { return SummarizeDelivery(note,files); },publish);
            return;
        }
        tools_->WhenReady(owner, [this,current,note,publish,owner,number,revision,files] {
            if (!current()) return;
            summaries_.Post([note,files,owner,number,revision,records=tools_->DisplayRecords(owner)] {
                auto summary = SummarizeDelivery(note,files);
                summary.outputPaths = deliveryOutputPaths(owner,number,revision,files,records);
                return summary;
            },publish);
        });
    });
}

void SessionUI::OpenReport(const ConversationDelivery& delivery,const QString& path) {
    const auto request=++reportRequest_;
    const auto title=QStringLiteral("工单 #%1 · 交付 R%2").arg(delivery.number).arg(delivery.version);
    if (path.isEmpty()) {
        if (!delivery.inlineNote.isEmpty()) ShowDeliveryNote(panel_,title,delivery.inlineNote);
        return;
    }
    const auto project=projects_->ActiveProjectId();
    if (!changes_) {
        QMessageBox::warning(panel_,QStringLiteral("无法打开交付附件"),QStringLiteral("交付快照服务不可用。"));
        return;
    }
    changes_->ReadAsync(project,delivery.snapshot,
        [this,panel=QPointer<QWidget>(panel_),project,request,title,path,number=delivery.number,
         version=delivery.version,snapshot=delivery.snapshot](const QList<ChangeSetFile>& files,const QString& error) {
            if (!panel || request!=reportRequest_ || project!=projects_->ActiveProjectId() ||
                stack_->currentWidget()!=panel_) return;
            const auto current=std::find_if(deliveries_.cbegin(),deliveries_.cend(),[&](const auto& row) {
                return row.number==number && row.version==version && row.snapshot==snapshot;
            });
            if (current==deliveries_.cend()) return;
            for (const auto& file : files) {
                if (file.path!=path) continue;
                auto report = file;
                const auto location = current->summary.outputPaths.value(path);
                if (!location.isEmpty()) report.path = location;
                ShowDeliveryReport(panel_,title,report);
                return;
            }
            QMessageBox::warning(panel_,QStringLiteral("无法打开交付附件"),
                                 error.isEmpty() ? QStringLiteral("该版本的快照中找不到此附件。") : error);
        });
}

void SessionUI::RefreshOutgoing() {
    if (!outgoingDirty_) return;
    outgoingDirty_ = false;
    outgoing_.clear();
    blockedTickets_.clear();
    if (!dispatchRecovery_ || displayedRole_ != AgentContextRole::ProjectLead || displayedSession_.isEmpty()) return;
    outgoing_ = dispatchRecovery_->OutgoingDispatches(displayedSession_);
    for (const auto& order : std::as_const(outgoing_))
        if (!order.work.userStopped && order.work.phase == "blocked") blockedTickets_.insert(order.work.number);
}

void SessionUI::UpdateDispatchNotice(const QString& draft) {
    duplicateDraft_ = false;
    const auto previous = shownDispatch_.work.number;
    shownDispatch_ = {};
    ui_.sendButton->setText(QStringLiteral("发送"));
    ui_.sendButton->setToolTip({});
    // A duplicate draft only guards the send action. Neither it nor the last
    // message may choose a ticket or hide older work in this session.
    QList<const AgentOutgoingDispatch*> orders;
    int firstBlocked = -1, selected = -1;
    for (const auto& order : std::as_const(outgoing_)) {
        if (order.work.userStopped) continue;
        if (!draft.isEmpty() && order.originalRequest == draft) duplicateDraft_ = true;
        if (order.work.phase == "blocked" && (firstBlocked < 0 || order.work.number == previous))
            firstBlocked = int(orders.size());
        if (order.work.number == chosenTicket_) selected = int(orders.size());
        orders.append(&order);
    }
    if (orders.isEmpty()) {
        chosenTicket_ = 0;
        ui_.dispatchNotice->hide();
        return;
    }
    if (selected < 0) {
        chosenTicket_ = 0;
        selected = qMax(0, firstBlocked);
    }
    auto* choice = ui_.dispatchChoice;
    const QSignalBlocker blocker(choice);
    if (choice->count() != orders.size()) choice->clear();
    QStringList otherBlocked;
    for (qsizetype i = 0; i < orders.size(); ++i) {
        const auto number = orders[i]->work.number;
        auto label = QStringLiteral("#%1").arg(number);
        if (blockedTickets_.contains(number)) {
            if (i != selected && otherBlocked.size() < 2) otherBlocked.append(label);
            label += QStringLiteral(" 受阻");
        }
        if (!choice->itemData(i).isValid() || choice->itemData(i).toLongLong() != number) {
            if (choice->count() > i) choice->removeItem(i);
            choice->insertItem(i, label, number);
        } else if (choice->itemText(i) != label) choice->setItemText(i, label);
    }
    choice->setCurrentIndex(selected);
    choice->setVisible(orders.size() > 1);
    shownDispatch_ = *orders[selected];
    const auto& order = shownDispatch_;
    const auto& work = order.work;
    const bool blocked = work.phase == "blocked";
    const auto ticket = QStringLiteral("工单 #%1").arg(work.number);
    const auto resume = QStringLiteral("继续原单 #%1").arg(work.number);
    const auto phase = blocked ? QStringLiteral("执行受阻") : work.phase == "running" ? QStringLiteral("执行中")
                     : work.phase == "queued" ? QStringLiteral("已排队") : work.phase == "waiting" ? QStringLiteral("等待依赖")
                     : QStringLiteral("正在核对并启动");
    auto* frame = ui_.dispatchNotice;
    if (frame->property("blocked").toBool() != blocked) {
        frame->setProperty("blocked", blocked);
        for (QWidget* w : {static_cast<QWidget*>(frame), static_cast<QWidget*>(ui_.dispatchTitle)}) {
            w->style()->unpolish(w);
            w->style()->polish(w);
        }
    }
    const auto issue = dispatchBlockerText(work);
    auto headline = issue.current ? issue.cause : issue.cause.isEmpty() ? phase : QStringLiteral("上次受阻 · ") + issue.cause;
    const auto others = blockedTickets_.size() - (blocked ? 1 : 0);
    if (others > 0) headline += QStringLiteral(" · 另有 %1").arg(otherBlocked.join("、")) +
        (others > otherBlocked.size() ? QStringLiteral(" 等 %1 单受阻").arg(others) : QStringLiteral(" 受阻"));
    ui_.dispatchTitle->setText(QStringLiteral("%1 · %2　%3").arg(ticket, order.ownerName, headline));
    const auto detail = issue.current ? issue.guidance : blocked ? sessionErrorText(work.detail) : order.title;
    auto reason = issue.guidance;
    if (!blocked) reason = order.title.simplified().left(100);
    else if (!issue.current && (reason.isEmpty() || work.blockerCode == "execution_failed")) {
        const auto summary = failureSummary(detail).simplified().left(160);
        if (!summary.isEmpty()) reason = reason.isEmpty() ? summary : reason + " " + summary;
        if (reason.isEmpty()) reason = QStringLiteral("请查看执行会话，核对工单状态。");
    }
    ui_.dispatchReason->setText(reason);
    frame->setToolTip(QStringLiteral("<qt>%1<br/>%2</qt>").arg(order.title.toHtmlEscaped(), detail.toHtmlEscaped()));
    ui_.blockedPeerButton->setAccessibleName(QStringLiteral("查看 %1 的%2").arg(order.ownerName, ticket));
    ui_.resumePeerButton->setText(resume);
    const bool singleRepeat = duplicateDraft_ && orders.size() == 1;
    ui_.resumePeerButton->setVisible(order.canContinue && !singleRepeat);
    ui_.resumePeerButton->setEnabled(order.canContinue && canSend_ && !singleRepeat);
    if (duplicateDraft_) {
        ui_.sendButton->setEnabled(canSend_ && singleRepeat && order.canContinue);
        ui_.sendButton->setText(!singleRepeat ? QStringLiteral("重复请求") : order.canContinue ? resume : phase);
        ui_.sendButton->setToolTip(!singleRepeat ? QStringLiteral("请按编号核对原单，或修改消息发送新的要求。") :
            order.canContinue ? ui_.resumePeerButton->toolTip() :
            QStringLiteral("已有相同需求，请查看当前工单。修改消息内容可以发送新的要求。"));
    }
    frame->show();
}

void SessionUI::ResumeOutgoing() {
    if (!dispatchRecovery_ || !shownDispatch_.canContinue || !canSend_ || stack_->currentWidget() != panel_) return;
    const auto actor = displayedSession_;
    const auto order = shownDispatch_;
    const auto draft = ui_.messageInput->toPlainText();
    const bool consume = duplicateDraft_ && order.originalRequest == draft.trimmed() && ui_.sendButton->isEnabled();
    const auto epoch=selectionEpoch_;
    QString error;
    const bool accepted = dispatchRecovery_->ContinueDispatch(actor, order.work, error);
    if (epoch!=selectionEpoch_ || displayedSession_ != actor) return;
    if (accepted) {
        chosenTicket_ = order.work.number;
        if (consume && ui_.messageInput->toPlainText() == draft) ui_.messageInput->clear();
    }
    // The new turn runs in the peer session. Keep the requester's reading position.
    outgoingDirty_ = true;
    RefreshConversation(sessions_->Conversation(actor));
    if (!accepted) {
        ui_.sessionStatus->setText(sessionErrorText(error));
        ui_.sessionStatus->show();
    }
}

void SessionUI::LoadHistoryPage(const QString& session, const QString& thread, HistoryDone done) {
    // Both views consume the same native cursor. A view switch while a request
    // is in flight can subscribe to its result, never advance it a second time.
    const auto key=qMakePair(session,thread);
    auto& waiting=historyRequests_[key];
    waiting.append(std::move(done));
    if (waiting.size()>1) return;
    nativePages_->LoadEarlierTurns(session,thread,[this,guard=QPointer<QWidget>(panel_),key](const QString& error) {
        if (!guard) return;
        const auto callbacks=historyRequests_.take(key);
        for (const auto& callback : callbacks) {
            if (!guard) break;
            callback(error);
        }
    });
}

void SessionUI::CancelConversationLoad() {
    ++historyGeneration_;
    loadingConversation_=false;
    loadingBefore_.clear();
    historyNotice_->hide();
    olderRequests_->setEnabled(true);
}

void SessionUI::ShowLatestConversation() {
    if (stack_->currentWidget()!=panel_ || displayedSession_.isEmpty()) return;
    const bool changePage=requestPage_>0 || loadingConversation_ || !requestStarts_.isEmpty();
    requestStarts_.clear();
    requestPage_=0;
    if (changePage) {
        CancelConversationLoad();
        ++reportRequest_;
        RefreshConversation(sessions_->Conversation(displayedSession_));
        // A restored page can retain stale table positions after a prepend.
        // Resolve the current page once before reading its scroll range. Live
        // output on the same page keeps the incremental layout.
        auto* document = ui_.messageHistory->document();
        document->markContentsDirty(0, document->characterCount());
        (void)document->size();
    }
    ui_.messageHistory->FollowEnd();
}

void SessionUI::ChangeTranscriptPage(QPushButton* button) {
    if (stack_->currentWidget()!=panel_ || displayedSession_.isEmpty()) return;
    if (button==olderRequests_) {
        if (loadingConversation_) return;
        if (firstRequest_.isEmpty()) { LoadEarlierConversation(); return; }
        if (requestStarts_.value(requestPage_)!=firstRequest_) {
            requestStarts_.resize(requestPage_);
            requestStarts_.append(firstRequest_);
        }
        ++requestPage_;
    } else if (button==newerRequests_ && requestPage_>0) {
        --requestPage_;
    } else return;
    ui_.messageHistory->PauseFollowing();
    CancelConversationLoad();
    ++reportRequest_;
    RefreshConversation(sessions_->Conversation(displayedSession_));
    auto* scroll=ui_.messageHistory->verticalScrollBar();
    if (!requestPage_ && scroll->maximum()==0) ui_.messageHistory->FollowEnd();
    else ui_.messageHistory->Position(button==newerRequests_ ? 0 : scroll->maximum());
}

void SessionUI::LoadEarlierConversation() {
    const auto session=displayedSession_, thread=transcriptThread_, project=projects_->ActiveProjectId();
    if (!nativePages_ || thread.isEmpty() || !nativePages_->HasEarlierTurns(session,thread)) return;
    const auto state=sessions_->Conversation(session);
    loadingBefore_=state.messages.isEmpty() ? QString{} : state.messages.first().turnId;
    loadingConversation_=true;
    UpdateComposerActions();
    olderRequests_->setEnabled(false);
    historyNotice_->setText(QStringLiteral("正在读取更早的对话…"));
    historyNotice_->show();
    const auto generation=++historyGeneration_;
    const auto revision=ui_.messageHistory->ReadingRevision();
    LoadHistoryPage(session,thread,[this,generation,revision,session,thread,project](const QString& error) {
        if (generation!=historyGeneration_ || session!=displayedSession_ || thread!=transcriptThread_ ||
            project!=projects_->ActiveProjectId() || session!=sessions_->ActiveSessionId(project) ||
            stack_->currentWidget()!=panel_) return;
        const auto before=loadingBefore_;
        CancelConversationLoad();
        const auto members=sessions_->Sessions(project);
        if (std::none_of(members.cbegin(),members.cend(),[&](const auto& member) {
            return member.id==session && member.threadId==thread;
        })) return;
        const auto state=sessions_->Conversation(session);
        // EarlierHistory has already been merged by the session module. Only
        // move the viewport if this exact boundary has a new prefix.
        if (error.isEmpty() && !state.messages.isEmpty() && state.messages.first().turnId!=before) {
            if (!before.isEmpty() && std::any_of(state.messages.cbegin(),state.messages.cend(),
                    [&](const auto& m){ return m.turnId==before; })) {
                firstRequest_=before;
                if (revision!=ui_.messageHistory->ReadingRevision()) {
                    // A scroll during the fetch supersedes the pending jump.
                    // Keep this page's lower bound when the prepend filled a partial page.
                    requestStarts_.resize(requestPage_+1);
                    requestStarts_[requestPage_]=before;
                    RefreshConversation(state);
                    return;
                }
                ChangeTranscriptPage(olderRequests_);
                return;
            }
            if (before.isEmpty()) {
                RefreshConversation(state);
                return;
            }
        }
        RefreshConversation(state);
        historyNotice_->setText(error.isEmpty() ? QStringLiteral("此页没有新增的对话消息。") : sessionErrorText(error));
        historyNotice_->show();
    });
}

void SessionUI::DisplayTranscript(const QString& thread, const AgentConversation& state) {
    // Page by human request so that automatic reviews and result cards stay
    // together. The original message indices still identify dispatch receipts.
    constexpr int requestsPerPage=20;
    if (transcriptThread_!=thread) {
        transcriptThread_=thread;
        CancelConversationLoad();
        requestStarts_.clear();
        requestPage_=0;
    }
    const auto& messages=state.messages;
    if (loadingConversation_ && !messages.isEmpty() && messages.first().turnId!=loadingBefore_) return;
    auto end=messages.size();
    if (requestPage_>0) {
        const auto& anchor=requestStarts_.at(requestPage_-1);
        while (end>0 && messages.at(end-1).turnId!=anchor) --end;
        while (end>0 && messages.at(end-1).turnId==anchor) --end;
        if (end==0) {
            requestStarts_.clear();
            requestPage_=0;
            end=messages.size();
        }
    }
    // Preserve partial pages when a native prepend extends the local history.
    const auto lower=requestStarts_.value(requestPage_);
    qsizetype first=0;
    int count=0;
    for (auto i=end; i>0;) {
        const auto& message=messages.at(--i);
        if (message.turnId.isEmpty()) continue;
        if ((!lower.isEmpty() && message.turnId==lower) || (message.role=="user" && ++count==requestsPerPage)) {
            first=i;
            while (first>0 && messages.at(first-1).turnId==message.turnId) --first;
            break;
        }
    }
    firstRequest_=first>0 ? messages.at(first).turnId : QString{};
    const auto native=nativePages_ && !thread.isEmpty() && nativePages_->HasEarlierTurns(displayedSession_,thread);
    olderRequests_->setVisible(first>0 || loadingConversation_ || native);
    newerRequests_->setVisible(requestPage_>0);
    latestRequests_->setVisible(requestPage_>0 || !ui_.messageHistory->Following());
    auto page=state;
    if (first || end<messages.size()) page.messages=messages.mid(first,end-first);
    if (end<messages.size()) {
        page.busy=false;
        page.interrupted=false;
        page.error.clear();
    }
    QList<SessionDispatchReceipt> receipts;
    if (dispatchReceipts_ && first<end) {
        for (auto receipt : dispatchReceipts_->DispatchReceipts(displayedSession_,first,end)) {
            if (receipt.afterMessage<first || receipt.afterMessage>=end) continue;
            receipt.afterMessage-=first;
            receipts.append(std::move(receipt));
        }
    }
    QList<ConversationDelivery> visible;
    QHash<QString,QString> acceptanceFailures;
    const auto* workflow = dynamic_cast<const ISessionWorkflow*>(collaboration_);
    const auto project = projects_->ActiveProjectId();
    QSet<QString> checked, userTurns;
    for (const auto& message : std::as_const(page.messages)) {
        if (message.role=="user" && !userTurns.contains(message.turnId)) {
            userTurns.insert(message.turnId);
            const auto indices=deliveriesByTurn_.value({thread,message.turnId});
            for (const auto index : indices) {
                const auto& delivery=deliveries_.at(index);
                visible.append(delivery);
                if (deferredSummaries_.contains(delivery.number))
                    ReadSummary(project,delivery,deferredSummaries_.take(delivery.number));
            }
        }
        if (!workflow || message.turnId.isEmpty() || checked.contains(message.turnId) ||
            (page.busy && page.lastTurnId == message.turnId)) continue;
        checked.insert(message.turnId);
        const auto reason = workflow->AcceptanceFailure(project, displayedSession_, thread, message.turnId);
        if (!reason.isEmpty()) acceptanceFailures.insert(message.turnId, reason);
    }
    ui_.messageHistory->Display(displayedSession_,thread,page,receipts,ticketNumbers_,*history_,blockedTickets_,
                                visible,projectRoot_,publishedByThread_.value(thread),acceptanceFailures);
}

void SessionUI::RefreshStatusTime() {
    // The clock never refreshes the transcript, reads history, or moves focus.
    if (!statusClock_->isActive() || stack_->currentWidget()!=panel_) return;
    const auto seconds=qMax<qint64>(0,QDateTime::currentMSecsSinceEpoch()-statusSince_)/1000;
    const auto two=[](qint64 value) { return QString::number(value).rightJustified(2,'0'); };
    auto elapsed=two(seconds/60%60)+':'+two(seconds%60);
    if (seconds>=3600) elapsed=two(seconds/3600)+':'+elapsed;
    const auto suffix=QStringLiteral(" · 已用时 ")+elapsed;
    const auto metrics=ui_.sessionStatus->fontMetrics();
    const int width=panel_->contentsRect().width()-ui_.conversationLayout->contentsMargins().left()
                    -ui_.conversationLayout->contentsMargins().right()
                    -(ui_.viewCommandButton->isHidden() ? 0 : ui_.viewCommandButton->sizeHint().width()+12);
    auto text=metrics.elidedText(busyStatus_,Qt::ElideMiddle,qMax(120,width-metrics.horizontalAdvance(suffix)))+suffix;
    if (!lastReceipt_.isEmpty())
        text+='\n'+metrics.elidedText(QStringLiteral("上步：")+lastReceipt_,Qt::ElideRight,qMax(120,width));
    if (ui_.sessionStatus->text()!=text) ui_.sessionStatus->setText(text);
}

void SessionUI::RefreshConversation(const AgentConversation& state) {
    if (stack_->currentWidget()!=panel_ || openingRecord_ || (recordDialog_ && recordDialog_->isVisible())) {
        conversationDirty_=true;
        return;
    }
    conversationDirty_=false;
    RefreshUnsentList(state.drafts);
    const bool selected = !displayedSession_.isEmpty();
    QString thread;
    for (const auto& session : sessions_->Sessions(projects_->ActiveProjectId()))
        if (session.id==displayedSession_) { thread=session.threadId; break; }
    // During admission lastTurnId can still refer to the preceding, finished turn.
    const bool live=state.busy && (state.canInterrupt || state.stopping) && !state.lastTurnId.isEmpty();
    const auto commandTurn=(state.busy && !live) || state.queueCancelled ? QString{} : state.lastTurnId;
    if (commandRef_.parentTurnId != commandTurn || commandRef_.parentThreadId != thread || commandsDirty_)
        RefreshCommandStatus(thread,commandTurn);
    if (toolsDirty_) RefreshActiveTools();
    commandsDirty_=toolsDirty_=false;
    RefreshOutgoing();
    DisplayTranscript(thread,state);
    continueTurn_ = {};
    QString status = sessionErrorText(state.error);
    qint64 startedMs=0;
    lastReceipt_.clear();
    // Share the host projection with both composer guards. A denied order is
    // absent from RecoverableDispatch and can still have a live explanation.
    const auto ownedWork = selected && !state.busy ? sessions_->CollaborationWork(displayedSession_)
                                                   : QList<AgentCollaborationWork>{};
    recoverable_ = selected && dispatchRecovery_ ? dispatchRecovery_->RecoverableDispatch(displayedSession_)
                                                  : AgentCollaborationWork{};
    ui_.continueTicketButton->setVisible(recoverable_.number != 0);
    ui_.continueTicketButton->setEnabled(recoverable_.number != 0);
    ui_.sessionStatus->setToolTip({});
    if (!selected) {
        status = projects_->ActiveProjectId().isEmpty() ? QStringLiteral("请先打开项目工作区。")
                                                        : QStringLiteral("请在左侧新建或选择会话。");
    } else if (state.busy && (status.isEmpty() || state.stopping)) {
        const AgentTraceRef ref{displayedSession_,thread,state.lastTurnId,{}};
        ConversationTranscript::TurnProgress progress;
        if (live) {
            if (const auto turn=history_->FindTurn(ref)) startedMs=turn->startedMs;
            progress=ui_.messageHistory->ProgressFor(ref,*history_);
            lastReceipt_=progress.lastReceipt;
        } else startedMs=waitingSince_.value(displayedSession_);
        const auto wait=AgentPresentation::executionWait(state.executionPhase);
        const auto tool=activeToolActions_.value({thread,state.lastTurnId},progress.currentTool);
        if (state.stopping) status=QStringLiteral("正在停止，等待本轮结束");
        else if (!wait.isEmpty()) status=state.waitingGoal.isEmpty() ? wait : wait+" · "+state.waitingGoal;
        else if (!live) status=QStringLiteral("正在准备会话");
        else if (!commandActivity_.isEmpty()) status=commandActivity_;
        else if (!tool.isEmpty()) status=QStringLiteral("正在")+tool;
        else {
            const auto snapshot=SessionActivity::capture(*tasks_,*runs_,ref);
            int children=0;
            for (const auto& task : snapshot.tasks)
                if (AgentPresentation::active(snapshot.runFor(task.id).status)) ++children;
            if (children) status=AgentPresentation::mainState(state,children);
            else if (progress.answering || (!state.messages.isEmpty() &&
                     state.messages.constLast().turnId==state.lastTurnId && state.messages.constLast().role=="assistant"))
                status=QStringLiteral("正在接收回复");
            else if (progress.processingReceipt) status=QStringLiteral("处理回执，等待模型响应");
            else status=QStringLiteral("等待模型响应");
        }
    } else if (recoverable_.number) {
        ui_.continueTicketButton->setText(QStringLiteral("继续原单 #%1").arg(recoverable_.number));
        if (!recoverable_.detail.isEmpty()) status = sessionErrorText(recoverable_.detail);
        ui_.sessionStatus->setToolTip(QStringLiteral("<qt>%1</qt>").arg(status.toHtmlEscaped()));
        status = (recoverable_.kind == "review" ? QStringLiteral("工单 #%1 已交付，待签收。%2") :
                                                 QStringLiteral("工单 #%1 上次未交付。%2"))
                     .arg(recoverable_.number).arg(failureSummary(status));
    } else if (!thread.isEmpty() && CanContinueTurn(state, ownedWork)) {
        continueTurn_ = {displayedSession_,thread,state.lastTurnId,{}};
        status = QStringLiteral("可在下方发送补充说明。");
    } else if (status.isEmpty()) {
        if (state.queueCancelled) {
            status = QStringLiteral("已取消排队，本次请求尚未送达模型");
        }
        if (status.isEmpty() && !state.lastTurnId.isEmpty()) {
            const auto snapshot = SessionActivity::capture(*tasks_, *runs_, {displayedSession_, thread, state.lastTurnId, {}});
            if (state.interrupted) status = QStringLiteral("本轮已停止");
            else if (!snapshot.tasks.isEmpty())
                status = QStringLiteral("本轮已结束 · %1 个子任务，详情见会话树").arg(snapshot.tasks.size());
            else if (!commandSummary_.isEmpty()) status = QStringLiteral("本轮已结束");
            if (!commandSummary_.isEmpty()) status += QStringLiteral(" · ") + commandSummary_;
        }
    }
    QStringList denials;
    bool deniedTurn = false;
    for (const auto& work : ownedWork) {
        if (work.phase != "blocked" || work.userStopped || work.number == recoverable_.number ||
            work.continueBlockReason.isEmpty()) continue;
        const auto notice = QStringLiteral("工单 #%1 当前无法继续 · ").arg(work.number) + work.continueBlockReason;
        if (work.turnId == state.lastTurnId) {
            denials.prepend(notice);
            deniedTurn = true;
        } else denials.append(notice);
    }
    if (!denials.isEmpty()) {
        if (deniedTurn && !recoverable_.number && !state.queueCancelled) status.clear();
        const auto extra = status.isEmpty() ? QString{} : "\n" + status;
        ui_.sessionStatus->setToolTip(QStringLiteral("<qt>%1</qt>").arg((denials.join('\n') + extra).toHtmlEscaped().replace('\n', "<br>")));
        status = denials.first();
        if (denials.size() > 1) status += QStringLiteral("（另有 %1 单，悬停查看）").arg(denials.size() - 1);
        status += extra;
    }
    ui_.viewCommandButton->setVisible(selected && !commandCallId_.isEmpty());
    if (startedMs>0 && startedMs<=QDateTime::currentMSecsSinceEpoch()) {
        busyStatus_=status.simplified();
        statusSince_=startedMs;
        const auto detail=lastReceipt_.isEmpty() ? busyStatus_ : busyStatus_+'\n'+lastReceipt_;
        ui_.sessionStatus->setToolTip("<qt>"+detail.toHtmlEscaped().replace('\n',"<br>")+"</qt>");
        if (!statusClock_->isActive()) statusClock_->start();
        RefreshStatusTime();
    } else {
        statusClock_->stop();
        if (!lastReceipt_.isEmpty()) status+=QStringLiteral("\n上步：")+lastReceipt_;
        ui_.sessionStatus->setText(status);
    }
    ui_.sessionStatus->setVisible(!status.isEmpty());
    ui_.messageInput->setEnabled(selected);
    reaAnalysisButton_->setEnabled(selected);
    const bool queued = state.executionPhase == "queued";
    const bool canChangeModel = CanChangeModel(state, ownedWork);
    if (!canChangeModel && ui_.sessionModelProfile->isEnabled()) ui_.sessionModelProfile->hidePopup();
    ui_.sessionModelProfile->setEnabled(canChangeModel);
    ui_.interruptButton->setText(queued ? QStringLiteral("取消排队") : QStringLiteral("停止"));
    ui_.interruptButton->setEnabled(selected && (queued || state.canInterrupt));
    canSend_ = selected && !state.busy;
    if (!canSend_) ui_.approvalModeButton->menu()->hide();
    ui_.approvalModeButton->setEnabled(canSend_);
    approvalModes_->setEnabled(canSend_);
    UpdateComposerActions();
}

void SessionUI::RefreshCommandStatus(const QString& thread, const QString& turnId) {
    commandRef_ = {displayedSession_,thread,turnId,{}};
    commandActivity_.clear();
    commandSummary_.clear();
    commandCallId_.clear();
    if (displayedSession_.isEmpty() || thread.isEmpty() || turnId.isEmpty()) return;
    const auto records=approvals_->Records(displayedSession_);
    commandActivity_ = CommandPresentation::activity(records,thread,turnId);

    int executed = 0, nonzero = 0;
    const ProjectCommandRecord* latestCommand = nullptr;
    const ProjectCommandRecord* latestNonzero = nullptr;
    const ProjectCommandRecord* last = nullptr;
    for (const auto& r : records) {
        if (r.sessionId != displayedSession_ || r.threadId != thread || r.turnId != turnId) continue;
        last=&r;
        if (!CommandPresentation::isCommand(r)) continue;
        latestCommand = &r;
        if (!r.exitCode) continue;
        ++executed;
        if (*r.exitCode != 0) { ++nonzero; latestNonzero = &r; }
    }
    if (!last) return;
    const auto* detail = latestCommand && latestCommand->status == "running" ? latestCommand
                        : latestNonzero ? latestNonzero : latestCommand;
    if (detail) commandCallId_ = detail->callId;
    if (executed) {
        commandSummary_ = QStringLiteral("执行 %1 条命令").arg(executed);
        if (nonzero)
            commandSummary_ += QStringLiteral("，%1 条非零退出（最近非零退出码 %2）").arg(nonzero).arg(*latestNonzero->exitCode);
        if (!latestCommand->exitCode)
            commandSummary_ += QStringLiteral(" · 最近命令%1").arg(CommandPresentation::status(*latestCommand));
    } else {
        const auto& r = latestCommand ? *latestCommand : *last;
        commandSummary_ = (r.kind == "autoReview" ? QString{} : CommandPresentation::operation(r)) + CommandPresentation::status(r);
    }
}

void SessionUI::RefreshActiveTools() {
    activeToolActions_.clear();
    publishedByThread_.clear();
    if (displayedSession_.isEmpty()) return;
    const auto records = tools_->DisplayRecords(displayedSession_);
    for (const auto& record : records) {
        if (record.status == "running" && record.call.sessionId == displayedSession_)
            activeToolActions_.insert({record.call.threadId,record.call.turnId}, ProjectToolPresentation::action(record.call));
        // Only completed publications have an output binding. Use the original
        // turn's destination even if the project output directory has changed.
        const auto& call=record.call;
        if (record.status!="completed" || call.outputDirectory.isEmpty() || call.sessionId!=displayedSession_ ||
            call.turnId.isEmpty() || call.threadId.isEmpty() || call.ticketNumber ||
            (call.name!="create_file" && call.name!="export_command")) continue;
        const auto name=ProjectOutputPath::relative(call.arguments.value("path").toString());
        if (name.isEmpty()) continue;
        const auto path=QDir(call.outputDirectory).filePath(name);
        if (IsLocalReplyDocument(path)) publishedByThread_[call.threadId][call.turnId].append(path);
    }
}

void SessionUI::RefreshUnsentList(QList<AgentDraft> drafts) {
    const auto edit = editingDrafts_.value(displayedSession_);
    if (!edit.id.isEmpty()) drafts.removeIf([&](const AgentDraft& d) { return d.id == edit.id; });
    ui_.discardDraftButton->setVisible(!edit.id.isEmpty());
    ui_.draftSkillWarning->setVisible(edit.needsReselection);
    auto* box = ui_.unsentSelector;
    // The session owns delivery reconciliation. Identical messages can have
    // different selected skills and must be distinguished by id.
    bool changed = box->count() != drafts.size();
    for (int i = 0; !changed && i < box->count(); ++i)
        changed = box->itemData(i) != drafts.at(i).id ||
                  box->itemData(i, Qt::UserRole + 1) != drafts.at(i).submissionId;
    box->setVisible(!drafts.isEmpty());
    ui_.recoverUnsentButton->setVisible(!drafts.isEmpty());
    if (!changed) return;
    const auto previous = box->currentData();
    const QSignalBlocker blocker(box);
    box->clear();
    for (const auto& draft : drafts) {
        const auto preview = box->fontMetrics().elidedText(draft.text.simplified(), Qt::ElideRight, 320);
        const auto label = draft.submissionId.isEmpty() ? QStringLiteral("草稿") : QStringLiteral("未确认送达");
        const auto index = box->count();
        box->addItem(QStringLiteral("%1 · %2 · %3").arg(label).arg(index + 1).arg(preview), draft.id);
        box->setItemData(index, draft.submissionId, Qt::UserRole + 1);
        if (!draft.skills.isEmpty())
            box->setItemData(index, QStringLiteral("已选 %1 项技能").arg(draft.skills.size()), Qt::ToolTipRole);
    }
    const int index = box->findData(previous);
    box->setCurrentIndex(index >= 0 ? index : box->count() - 1);
}

void SessionUI::RecoverUnsent() {
    const auto session = displayedSession_;
    const auto id = ui_.unsentSelector->currentData().toString();
    if (id.isEmpty() || session.isEmpty() || stack_->currentWidget() != panel_ || composition_->active() ||
        sessions_->ActiveSessionId(projects_->ActiveProjectId()) != session) return;
    const auto drafts = sessions_->Conversation(session).drafts;
    const auto selected = std::find_if(drafts.cbegin(), drafts.cend(), [&](const auto& d) { return d.id == id; });
    if (selected == drafts.cend()) {
        RefreshUnsentList(drafts);
        return;
    }
    if (!ui_.messageInput->toPlainText().isEmpty()) {
        QGuiApplication::clipboard()->setText(selected->text);
        return;
    }
    AgentDraft draft;
    QString error;
    if (!sessions_->TakeDraft(session, id, draft, error)) {
        ui_.sessionStatus->setText(sessionErrorText(error));
        ui_.sessionStatus->show();
        return;
    }
    if (displayedSession_ != session || !ui_.messageInput->document()->isEmpty()) return;
    ui_.messageInput->setPlainText(draft.text);
    ui_.messageInput->moveCursor(QTextCursor::End);
    const bool valid = skillSuggestions_ ? skillSuggestions_->Restore(session, draft)
                                         : draft.skills.isEmpty() && draft.skillSpans.isEmpty();
    editingDrafts_.insert(session, DraftEdit{id, !valid});
    ui_.messageInput->setFocus();
    RefreshUnsentList(sessions_->Conversation(session).drafts);
}

void SessionUI::DiscardRecoveredDraft() {
    const auto session = displayedSession_;
    const auto id = editingDrafts_.value(session).id;
    if (id.isEmpty() || session.isEmpty() || stack_->currentWidget() != panel_ || composition_->active() ||
        sessions_->ActiveSessionId(projects_->ActiveProjectId()) != session) return;
    const auto text = ui_.messageInput->toPlainText();
    QString error;
    if (!sessions_->DiscardDraft(session, id, error)) {
        ui_.sessionStatus->setText(sessionErrorText(error));
        ui_.sessionStatus->show();
        return;
    }
    FinishDraftEdit(session, id, text);
}

void SessionUI::FinishDraftEdit(const QString& session, const QString& id, const QString& text) {
    // Sending or discarding may notify listeners and switch sessions. Clear
    // only the editor that still holds this exact version of the draft.
    if (editingDrafts_.value(session).id != id) return;
    editingDrafts_.remove(session);
    if (displayedSession_ != session) {
        if (drafts_.value(session) == text) {
            drafts_.remove(session);
            if (skillSuggestions_) skillSuggestions_->Forget(session);
        }
        return;
    }
    if (ui_.messageInput->toPlainText() == text) {
        drafts_.remove(session);
        ui_.messageInput->clear();
    }
    RefreshUnsentList(sessions_->Conversation(session).drafts);
}

void SessionUI::UpdateComposerActions() {
    const auto draft = ui_.messageInput->toPlainText();
    ui_.sendButton->setEnabled(canSend_ && !draft.trimmed().isEmpty());
    UpdateDispatchNotice(draft.trimmed());
    const bool offer = canSend_ && draft.isEmpty() && !continueTurn_.sessionId.isEmpty() &&
                       stack_->currentWidget()==panel_ && !loadingConversation_ && requestPage_==0;
    ui_.continueTurnButton->setVisible(offer);
    ui_.continueTurnButton->setEnabled(offer);
    if (!offer) pressedTurn_ = {};
    if (ui_.unsentSelector->count() > 0)
        ui_.recoverUnsentButton->setText(draft.isEmpty() ? QStringLiteral("恢复到输入框") : QStringLiteral("复制原文"));
}

bool SessionUI::CanContinueTurn(const AgentConversation& state, const QList<AgentCollaborationWork>& ownedWork) const {
    if (state.busy || state.queueCancelled || state.interrupted || !state.executionPhase.isEmpty() ||
        !state.drafts.isEmpty() || requestPage_!=0 || loadingConversation_ || state.messages.isEmpty()) return false;
    const auto& last = state.messages.constLast();
    if (last.role!="turn_failure" || last.turnId.isEmpty() || last.turnId!=state.lastTurnId ||
        (!state.error.isEmpty() && turnFailureText(state.error)!=last.text)) return false;
    if (!outgoing_.isEmpty() ||
        sessions_->CollaborationTurn(displayedSession_,state.lastTurnId).number ||
        !ownedWork.isEmpty()) return false;
    if (execution_) {
        for (const auto& work : execution_->Work(projects_->ActiveProjectId()))
            if (work.owner==displayedSession_) return false;
    }
    // A host-only turn must never become a new ordinary user request.
    for (auto it=state.messages.crbegin(); it!=state.messages.crend() && it->turnId==state.lastTurnId; ++it) {
        if (it->role != "user") continue;
        AgentModelProfile profile;
        QString error;
        return !models_ || models_->ResolveModelProfile(ui_.sessionModelProfile->currentData().toString(),profile,error);
    }
    return false;
}

void SessionUI::ContinueTurn() {
    const auto expected = std::exchange(pressedTurn_,AgentTraceRef{});
    if (expected.sessionId.isEmpty() || expected!=continueTurn_ || stack_->currentWidget()!=panel_ ||
        displayedSession_!=expected.sessionId || sessions_->ActiveSessionId(projects_->ActiveProjectId())!=expected.sessionId ||
        requestPage_!=0 || loadingConversation_ || !ui_.messageInput->toPlainText().isEmpty()) return;
    // Re-read session, thread, terminal message and dispatch ownership at click time.
    RefreshConversation(sessions_->Conversation(expected.sessionId));
    if (continueTurn_!=expected || !ui_.continueTurnButton->isEnabled() || !ui_.continueTurnButton->isVisible()) return;
    ui_.continueTurnButton->setEnabled(false);
    Send(true);
}

void SessionUI::OpenReaAnalysis() {
    const auto project = projects_->ActiveProjectId();
    const auto owner = displayedSession_;
    if (reaDialog_ || stack_->currentWidget()!=panel_ || project.isEmpty() || owner.isEmpty() ||
        owner!=sessions_->ActiveSessionId(project) || !ui_.messageInput->isEnabled()) return;
    AgentProject selected;
    QString error;
    if (!SessionDirectories::boundProject(*projects_, project, selected, error)) {
        ui_.sessionStatus->setText(sessionErrorText(error));
        ui_.sessionStatus->show();
        return;
    }
    auto* dialog = new ReaAnalysisDialog(selected, dynamic_cast<IReaPreview*>(tools_), panel_);
    reaDialog_ = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    QObject::connect(dialog, &QDialog::finished, panel_, [this, dialog, project, owner](int result) {
        reaDialog_ = nullptr;
        if (result!=QDialog::Accepted || stack_->currentWidget()!=panel_ ||
            project!=projects_->ActiveProjectId() || owner!=displayedSession_ ||
            owner!=sessions_->ActiveSessionId(project) || dialog->request().isEmpty()) return;
        auto* input = ui_.messageInput;
        QTextCursor cursor(input->document());
        cursor.movePosition(QTextCursor::End);
        cursor.insertText((input->document()->isEmpty() ? QString{} : QStringLiteral("\n\n")) + dialog->request());
        input->setTextCursor(cursor);
        input->setFocus();
    });
    dialog->open();
}

void SessionUI::Send(bool continuation) {
    if (stack_->currentWidget()!=panel_ || composition_->active()) return;
    const auto id = displayedSession_;
    const auto draft = ui_.messageInput->toPlainText();
    if (continuation && (!draft.isEmpty() || duplicateDraft_)) return;
    const auto text = continuation ? QStringLiteral("继续") : draft;
    if (id.isEmpty() || text.trimmed().isEmpty() || !canSend_) return;
    if (duplicateDraft_) {
        if (shownDispatch_.canContinue && ui_.sendButton->isEnabled()) ResumeOutgoing();
        return;
    }
    QString error;
    INativeSkills::Selection skills;
    QList<AgentSkillSpan> locations;
    if (!continuation && skillSuggestions_ && !skillSuggestions_->Selected(id, text, skills, locations)) {
        ui_.sessionStatus->setText(QStringLiteral("无法核对技能位置，请删除原技能并用 $ 重新选择后发送。"));
        ui_.sessionStatus->show();
        return;
    }
    const auto draftId = continuation ? QString{} : editingDrafts_.value(id).id;
    const auto epoch=selectionEpoch_;
    if (sessions_->Send(id, text, error, skills, locations, draftId)) {
        if (!draftId.isEmpty()) FinishDraftEdit(id, draftId, draft);
        if (epoch!=selectionEpoch_ || displayedSession_!=id) return;
        if (draftId.isEmpty() && !continuation && ui_.messageInput->toPlainText()==draft) {
            drafts_.remove(id);
            ui_.messageInput->clear();
        }
        ShowLatestConversation();
    } else if (displayedSession_ == id) {
        if (continuation) RefreshConversation(sessions_->Conversation(id));
        ui_.sessionStatus->setText(sessionErrorText(error));
        ui_.sessionStatus->show();
    }
}

void SessionUI::Interrupt() {
    if (stack_->currentWidget()!=panel_) return;
    QString error;
    if (!sessions_->Interrupt(displayedSession_, error)) {
        statusClock_->stop();
        ui_.sessionStatus->setText(sessionErrorText(error));
        ui_.sessionStatus->show();
    }
}

void SessionUI::InspectTrace(const AgentTraceRef& ref) {
    inspecting_ = ref;
    stack_->setCurrentWidget(tracePage_);
    RefreshTrace();

}
void SessionUI::LeaveTrace() {
    inspecting_ = {};
    if (board_ && stack_->currentWidget()==board_) board_->Refresh();
    else if (stack_) stack_->setCurrentWidget(panel_);
}
void SessionUI::RefreshTrace() {
    traceDirty_=false;
    QString project,session;
    const auto pid=projects_->ActiveProjectId();
    for(const auto& p:projects_->Projects()) if(p.id==pid) project=p.name;
    for(const auto& s:sessions_->Sessions(pid)) if(s.id==inspecting_.sessionId) session=s.name;
    // The collaboration subscription already refreshed this session's records.
    // Trace deltas must not query the full ticket ledger again.
    const auto child = inspecting_.taskId.isEmpty() ? AgentRunRecord{} :
        SessionActivity::capture(*tasks_, *runs_, inspecting_).runFor(inspecting_.taskId);
    tracePage_->Display(*history_,inspecting_,project,session,child,
        inspecting_.sessionId==displayedSession_ ? conversationOrders_ : QList<CollaborationRequest>{});
}
void SessionUI::ShowBoard(bool board) {
    if(board && board_) {
        if(detail_) detail_->LeaveTrace();
        if (orders_) orders_->Hide();
        stack_->setCurrentWidget(board_);
        board_->Refresh();
    } else if(!inspecting_.sessionId.isEmpty()) {
        stack_->setCurrentWidget(tracePage_);
        if(detail_) detail_->InspectTrace(inspecting_);
        RefreshTrace();
    } else stack_->setCurrentWidget(panel_);
    if(boardListener_) boardListener_(stack_->currentWidget()==board_);
}
void SessionUI::Show() { if (stack_) stack_->show(); }
void SessionUI::Hide() { if (stack_) stack_->hide(); }

void SessionUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (statusClock_) statusClock_->stop();
    if (skillSuggestions_) skillSuggestions_->SetOwner({});
    skillSuggestions_ = nullptr;
    if (reaDialog_) reaDialog_->reject();
    ++historyGeneration_;
    historyRequests_.clear();
    nativePages_=nullptr;
    ++selectionEpoch_;
    ++reportRequest_;
    summaries_.Close();
    if (modelSubscription_) models_->UnsubscribeModelSettings(modelSubscription_);
    modelSubscription_ = 0;
    models_ = nullptr;
    execution_ = nullptr;
    if (runSubscription_) runs_->Unsubscribe(runSubscription_);
    if (budgetSubscription_) budgets_->Unsubscribe(budgetSubscription_);
    if (approvalSubscription_) approvals_->Unsubscribe(approvalSubscription_);
    if (toolSubscription_) tools_->Unsubscribe(toolSubscription_);
    toolSubscription_ = 0;
    tools_ = nullptr;
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    if (sessionSubscription_) sessions_->Unsubscribe(sessionSubscription_);
    projectSubscription_ = sessionSubscription_ = 0;
    if (collaborationSub_) collaboration_->Unsubscribe(collaborationSub_);
    boardListener_={};
    if (traceSubscription_) history_->UnsubscribeTrace(traceSubscription_);
    if (mounted_) api->RemoveCentralPage(stack_);
    else if (stack_) delete stack_;
    else delete panel_;
    mounted_ = false;
    canSend_ = false;
    panel_ = nullptr;
    projects_ = nullptr;
    sessions_ = nullptr;
    displayedSession_.clear();
    drafts_.clear();
    editingDrafts_.clear();
}
