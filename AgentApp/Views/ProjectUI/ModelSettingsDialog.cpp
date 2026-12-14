#include "ModelSettingsDialog.h"
#include "ModelConnectionTest.h"

#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QUuid>
#include <QVBoxLayout>
#include <limits>

namespace {
QPushButton* button(const char* id, const QString& title) {
    auto* result = new QPushButton(title);
    result->setObjectName(id);
    result->setAutoDefault(false);
    return result;
}

QLineEdit* field(const char* id, const QString& hint) {
    auto* result = new QLineEdit;
    result->setObjectName(id);
    result->setPlaceholderText(hint);
    return result;
}

QSpinBox* tokenField(const char* id) {
    auto* result = new QSpinBox;
    result->setObjectName(id);
    result->setRange(0, std::numeric_limits<int>::max());
    result->setSpecialValueText(QStringLiteral("自动"));
    return result;
}

QDoubleSpinBox* costField(const char* id) {
    auto* result = new QDoubleSpinBox;
    result->setObjectName(id);
    result->setDecimals(2);
    result->setRange(0.0, std::numeric_limits<int>::max() / 100.0);
    result->setSingleStep(0.10);
    result->setSpecialValueText(QStringLiteral("不限"));
    return result;
}

QLabel* message(const char* id) {
    auto* result = new QLabel;
    result->setObjectName(id);
    result->setTextFormat(Qt::PlainText);
    result->setWordWrap(true);
    return result;
}
}

ModelSettingsDialog::ModelSettingsDialog(IModelSettings& settings, QWidget* parent)
    : QDialog(parent), settings_(settings), draft_(settings.ModelSettings()), connection_(new ModelConnectionTest(this)) {
    setObjectName("modelSettingsDialog");
    setWindowTitle(QStringLiteral("模型服务"));
    const auto available = screen()->availableGeometry().size();
    resize(qMin(680, available.width() - 32), qMin(790, available.height() - 64));

    auto* layout = new QVBoxLayout(this);
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* body = new QWidget;
    auto* form = new QVBoxLayout(body);
    auto* notice = message("modelSettingsNotice");
    const auto active = settings_.ActiveModel();
    QString noticeText = QStringLiteral("保存后即可在会话中选择配置。应用默认模型重启后更新，当前为 %1。")
        .arg(active.model.isEmpty() ? QStringLiteral("未启用") : active.model);
    if (settings_.ModelEnvironmentOverride())
        noticeText += QStringLiteral("\n启动环境变量已覆盖模型设置。重启时仍会优先使用已设置的覆盖项。");
    const auto loadError = settings_.ModelSettingsLoadError();
    if (!loadError.isEmpty())
        noticeText += QStringLiteral("\n模型配置加载失败：%1").arg(loadError);
    notice->setText(noticeText);
    form->addWidget(notice);

    auto* profilesLabel = new QLabel(QStringLiteral("模型配置"));
    list_ = new QListWidget;
    list_->setObjectName("modelProfileList");
    list_->setAccessibleName(profilesLabel->text());
    list_->setMinimumHeight(64);
    list_->setMaximumHeight(140);
    profilesLabel->setBuddy(list_);
    form->addWidget(profilesLabel);
    form->addWidget(list_);
    auto* profileActions = new QHBoxLayout;
    auto* add = button("modelAdd", QStringLiteral("添加"));
    remove_ = button("modelRemove", QStringLiteral("移除"));
    makeDefault_ = button("modelMakeDefault", QStringLiteral("设为默认"));
    profileActions->addWidget(add);
    profileActions->addWidget(remove_);
    profileActions->addWidget(makeDefault_);
    profileActions->addStretch();
    form->addLayout(profileActions);

    editor_ = new QWidget;
    auto* fields = new QFormLayout(editor_);
    fields->setContentsMargins(0, 4, 0, 0);
    fields->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    fields->setRowWrapPolicy(QFormLayout::WrapLongRows);
    name_ = field("modelProfileName", QStringLiteral("例如 本地推理服务"));
    url_ = field("modelBaseUrl", QStringLiteral("http://127.0.0.1:8082/v1"));
    model_ = field("modelId", QStringLiteral("服务端使用的模型 ID"));
    key_ = field("modelApiKey", QStringLiteral("粘贴服务提供的 API Key，无需鉴权时留空"));
    key_->setEchoMode(QLineEdit::Password);
    context_ = tokenField("modelContextWindow");
    maxOutput_ = tokenField("modelMaxOutputTokens");
    outputBudget_ = tokenField("modelOutputBudgetTokens");
    fields->addRow(QStringLiteral("服务名称"), name_);
    fields->addRow(QStringLiteral("OpenAI Responses 基础 URL"), url_);
    fields->addRow(QStringLiteral("模型 ID"), model_);
    fields->addRow(QStringLiteral("API Key"), key_);
    fields->addRow(QStringLiteral("上下文窗口（tokens）"), context_);
    fields->addRow(QStringLiteral("单次最大输出（tokens）"), maxOutput_);
    fields->addRow(QStringLiteral("单次输出预算（tokens）"), outputBudget_);
    auto* limits = message("modelOutputHelp");
    limits->setText(QStringLiteral("输出填 0 表示自动。每次请求取模型最大输出与输出预算中的较小值，还受窗口和请求限制。"));
    fields->addRow(limits);
    taskBudget_ = costField("modelTaskBudget");
    dailyBudget_ = costField("modelDailyBudget");
    retryLimit_ = new QSpinBox;
    retryLimit_->setObjectName("modelRetryLimit");
    retryLimit_->setRange(-1, std::numeric_limits<int>::max());
    retryLimit_->setSpecialValueText(QStringLiteral("系统默认"));
    fields->addRow(QStringLiteral("单任务费用上限（元）"), taskBudget_);
    fields->addRow(QStringLiteral("每日费用上限（元）"), dailyBudget_);
    pricingHelp_ = message("modelPricingHelp");
    fields->addRow(pricingHelp_);
    fields->addRow(QStringLiteral("单任务自动重试上限（次）"), retryLimit_);
    auto* retryHelp = message("modelRetryHelp");
    retryHelp->setText(QStringLiteral("限制中继在整个任务中的自动重试次数。填 0 禁止自动重试，-1 跟随系统默认。"));
    fields->addRow(retryHelp);
    form->addWidget(editor_);
    auto* testRow = new QHBoxLayout;
    test_ = button("modelTestConnection", QStringLiteral("测试连接"));
    testStatus_ = message("modelTestStatus");
    testRow->addWidget(test_);
    testRow->addWidget(testStatus_, 1);
    form->addLayout(testRow);
    form->addStretch();
    scroll->setWidget(body);
    layout->addWidget(scroll, 1);

    error_ = message("modelSettingsError");
    error_->setVisible(false);
    layout->addWidget(error_);
    auto* actions = new QHBoxLayout;
    actions->addStretch();
    auto* cancel = button("modelCancel", QStringLiteral("取消"));
    auto* save = button("modelSave", QStringLiteral("保存"));
    save->setDefault(true);
    actions->addWidget(cancel);
    actions->addWidget(save);
    layout->addLayout(actions);

    connect(list_, &QListWidget::currentRowChanged, this, &ModelSettingsDialog::SelectProfile);
    connect(add, &QPushButton::clicked, this, &ModelSettingsDialog::AddProfile);
    connect(remove_, &QPushButton::clicked, this, &ModelSettingsDialog::RemoveProfile);
    connect(makeDefault_, &QPushButton::clicked, this, &ModelSettingsDialog::MakeDefault);
    for (auto* edit : {name_, url_, model_, key_})
        connect(edit, &QLineEdit::textChanged, this, &ModelSettingsDialog::FormEdited);
    for (auto* spin : {context_, maxOutput_, outputBudget_, retryLimit_})
        connect(spin, &QSpinBox::valueChanged, this, &ModelSettingsDialog::FormEdited);
    for (auto* spin : {taskBudget_, dailyBudget_})
        connect(spin, &QDoubleSpinBox::valueChanged, this, &ModelSettingsDialog::FormEdited);
    connect(test_, &QPushButton::clicked, this, &ModelSettingsDialog::TestConnection);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(save, &QPushButton::clicked, this, &ModelSettingsDialog::Save);

    int initial = 0;
    for (int row = 0; row < draft_.profiles.size(); ++row) {
        list_->addItem(QString{});
        UpdateListLabel(row);
        if (draft_.profiles.at(row).id == draft_.defaultId) initial = row;
    }
    if (draft_.profiles.isEmpty()) {
        SelectProfile(-1);
        error_->setText(QStringLiteral("暂无模型配置，请添加一个服务并设为默认。"));
        error_->show();
    } else {
        list_->setCurrentRow(initial);
    }
}

ModelSettingsDialog::~ModelSettingsDialog() {
    ++testGeneration_;
    connection_->Cancel();
}

void ModelSettingsDialog::hideEvent(QHideEvent* event) {
    ResetTest();
    QDialog::hideEvent(event);
}

void ModelSettingsDialog::SelectProfile(int row) {
    const QScopedValueRollback<bool> guard(loading_, true);
    selected_ = row;
    const bool selected = row >= 0 && row < draft_.profiles.size();
    const AgentModelProfile profile = selected ? draft_.profiles.at(row) : AgentModelProfile{};
    name_->setText(profile.name);
    url_->setText(profile.baseUrl);
    model_->setText(profile.model);
    key_->setText(profile.apiKey);
    context_->setValue(profile.contextWindow);
    maxOutput_->setValue(profile.maxOutputTokens);
    outputBudget_->setValue(profile.outputBudgetTokens);
    taskBudget_->setValue(profile.taskBudgetFen / 100.0);
    dailyBudget_->setValue(profile.dailyBudgetFen / 100.0);
    retryLimit_->setValue(profile.retryLimit);
    UpdatePricing(profile);
    editor_->setEnabled(selected);
    remove_->setEnabled(selected);
    makeDefault_->setEnabled(selected && profile.id != draft_.defaultId);
    error_->hide();
    ResetTest();
}

void ModelSettingsDialog::FormEdited() {
    if (loading_ || selected_ < 0) return;
    auto& profile = draft_.profiles[selected_];
    profile.name = name_->text();
    profile.baseUrl = url_->text();
    profile.model = model_->text();
    if (profile.apiKey != key_->text()) {
        profile.apiKey = key_->text();
        profile.legacyKeyPending = false;
    }
    profile.contextWindow = context_->value();
    profile.maxOutputTokens = maxOutput_->value();
    profile.outputBudgetTokens = outputBudget_->value();
    profile.taskBudgetFen = qRound(taskBudget_->value() * 100);
    profile.dailyBudgetFen = qRound(dailyBudget_->value() * 100);
    profile.retryLimit = retryLimit_->value();
    UpdatePricing(profile);
    UpdateListLabel(selected_);
    error_->hide();
    ResetTest();
}

void ModelSettingsDialog::UpdatePricing(const AgentModelProfile& profile) {
    const bool priced = profile.HasDeepSeekPricing();
    const bool hasLimits = profile.taskBudgetFen || profile.dailyBudgetFen;
    taskBudget_->setEnabled(priced || hasLimits);
    dailyBudget_->setEnabled(priced || hasLimits);
    if (priced) {
        pricingHelp_->setText(QStringLiteral("填 0 表示不限。请求前按估算预留。每日上限与 AgentApp 当天全部已计价的 DeepSeek 费用比较，"
                                             "按北京时间零点重置。工作日 09:00–12:00、14:00–18:00 按高峰价估算，"
                                             "法定节假日可能有差异，以服务商账单为准。"));
    } else {
        QString hint = QStringLiteral("仅 DeepSeek 官方 Flash 和 Pro 支持费用估算及上限。");
        if (hasLimits) hint += QStringLiteral("如需切换到此模型，请先将两项费用上限设为 0。");
        pricingHelp_->setText(hint);
    }
}

void ModelSettingsDialog::UpdateListLabel(int row) {
    const auto& profile = draft_.profiles.at(row);
    auto label = profile.name.trimmed();
    if (label.isEmpty()) label = QStringLiteral("未命名配置");
    if (profile.id == draft_.defaultId) label += QStringLiteral("（默认）");
    auto* item = list_->item(row);
    item->setText(label);
    item->setData(Qt::UserRole, profile.id);
}

void ModelSettingsDialog::AddProfile() {
    AgentModelProfile profile;
    profile.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (draft_.profiles.isEmpty()) draft_.defaultId = profile.id;
    draft_.profiles.append(profile);
    const int row = list_->count();
    list_->addItem(QString{});
    UpdateListLabel(row);
    list_->setCurrentRow(row);
    name_->setFocus();
}

void ModelSettingsDialog::RemoveProfile() {
    if (selected_ < 0) return;
    const int row = selected_;
    const auto removed = draft_.profiles.takeAt(row);
    const int next = qMin(row, list_->count() - 2);
    if (removed.id == draft_.defaultId)
        draft_.defaultId = next >= 0 ? draft_.profiles.at(next).id : QString{};
    {
        const QSignalBlocker guard(list_);
        delete list_->takeItem(row);
        if (next >= 0) UpdateListLabel(next);
        list_->setCurrentRow(next);
    }
    SelectProfile(next);
}

void ModelSettingsDialog::MakeDefault() {
    if (selected_ < 0) return;
    draft_.defaultId = draft_.profiles.at(selected_).id;
    for (int row = 0; row < list_->count(); ++row) UpdateListLabel(row);
    makeDefault_->setEnabled(false);
    error_->hide();
    ResetTest();
}

void ModelSettingsDialog::ResetTest() {
    ++testGeneration_;
    connection_->Cancel();
    testStatus_->clear();
    test_->setEnabled(selected_ >= 0);
}

void ModelSettingsDialog::TestConnection() {
    if (selected_ < 0) return;
    ResetTest();
    test_->setEnabled(false);
    testStatus_->setText(QStringLiteral("正在测试连接…"));
    const QPointer<ModelSettingsDialog> self(this);
    connection_->Start(draft_.profiles.at(selected_), [self, generation = testGeneration_](const QString& result) {
        if (!self || self->testGeneration_ != generation) return;
        self->testStatus_->setText(result);
        self->test_->setEnabled(true);
    });
}

void ModelSettingsDialog::Save() {
    QString error;
    if (draft_.profiles.isEmpty()) {
        error = QStringLiteral("请至少添加一个模型配置。");
    } else if (settings_.SaveModelSettings(draft_, error)) {
        accept();
        return;
    }
    error_->setText(error.isEmpty() ? QStringLiteral("无法保存模型设置。") : error);
    error_->show();
}
