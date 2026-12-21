#include "ModelSettingsDialog.h"
#include "Widgets.h"
#include "InputComposition.h"

#include <QFormLayout>
#include <QListWidget>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QUuid>
#include <QVBoxLayout>
#include <limits>

using namespace UiParts;

ModelSettingsDialog::ModelSettingsDialog(IModelSettings& settings, QWidget* parent)
    : QDialog(parent), settings_(settings), draft_(settings.ModelSettings()) {
    setObjectName("modelSettingsDialog");
    setWindowTitle(QStringLiteral("模型服务"));
    resize(QSize(600, 642).boundedTo(screen()->availableGeometry().size() - QSize(36, 68)));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(20, 16, 20, 16);
    layout->setSpacing(10);
    layout->addWidget(label("agentTitle", QStringLiteral("模型服务")));
    auto* hint = label("muted", QStringLiteral("连接支持 Responses API 的服务。已有会话时，保存后请等当前回合结束再重新连接。"));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    list_ = new QListWidget;
    list_->setObjectName("modelProfileList");
    list_->setMinimumHeight(65);
    list_->setMaximumHeight(140);
    layout->addWidget(list_, 1);
    auto* actions = new QHBoxLayout;
    auto* add = button("modelAdd", QStringLiteral("添加"));
    remove_ = button("modelRemove", QStringLiteral("移除"));
    makeDefault_ = button("modelMakeDefault", QStringLiteral("设为默认"));
    for (auto* b : {add, remove_, makeDefault_}) actions->addWidget(b);
    actions->addStretch();
    layout->addLayout(actions);

    auto* scroll = new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    form_ = new QWidget;
    auto* form = new QFormLayout(form_);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setSpacing(10);
    name_ = field("modelProfileName", QStringLiteral("服务名称"));
    base_ = field("modelBaseUrl", QStringLiteral("https://example.com/v1"));
    model_ = field("modelId", QStringLiteral("服务提供的模型 ID"));
    key_ = field("modelApiKey");
    key_->setEchoMode(QLineEdit::Password);
    key_->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhSensitiveData | Qt::ImhNoPredictiveText);
    clearKey_ = button("modelClearKey", QStringLiteral("清除"));
    keyNote_ = label("muted");
    keyNote_->setWordWrap(true);
    auto* keyLine = new QHBoxLayout;
    keyLine->addWidget(key_, 1);
    keyLine->addWidget(clearKey_);
    context_ = new QSpinBox;
    context_->setObjectName("modelContextWindow");
    context_->setRange(0, std::numeric_limits<int>::max());
    context_->setSpecialValueText(QStringLiteral("自动"));
    form->addRow(QStringLiteral("服务名称"), name_);
    form->addRow(QStringLiteral("基础 URL"), base_);
    form->addRow(QStringLiteral("模型 ID"), model_);
    form->addRow(QStringLiteral("API Key"), keyLine);
    form->addRow(keyNote_);
    form->addRow(QStringLiteral("上下文窗口（tokens）"), context_);
    scroll->setWidget(form_);
    layout->addWidget(scroll, 3);
    error_ = label("modelError", settings.ModelSettingsLoadError());
    error_->setWordWrap(true);
    layout->addWidget(error_);
    auto* footer = new QHBoxLayout;
    auto* cancel = button("modelCancel", QStringLiteral("取消"));
    auto* saveButton = button("modelSave", QStringLiteral("保存"), true);
    footer->addStretch();
    footer->addWidget(cancel);
    footer->addWidget(saveButton);
    layout->addLayout(footer);
    for (auto* editor : {name_, base_, model_, key_}) new InputComposition(editor);

    connect(list_, &QListWidget::currentRowChanged, this, &ModelSettingsDialog::select);
    connect(add, &QPushButton::clicked, this, [this] {
        AgentModelProfile profile;
        profile.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        draft_.profiles.append(profile);
        if (draft_.defaultId.isEmpty()) draft_.defaultId = profile.id;
        refreshNames();
        list_->setCurrentRow(list_->count() - 1);
        name_->setFocus();
    });
    connect(remove_, &QPushButton::clicked, this, [this] {
        if (selected_ < 0) return;
        const auto row = selected_;
        if (draft_.profiles.takeAt(row).id == draft_.defaultId) draft_.defaultId.clear();
        select(-1);
        refreshNames();
        list_->setCurrentRow(qMin(row, list_->count() - 1));
        select(list_->currentRow());
        if (draft_.defaultId.isEmpty()) error_->setText(QStringLiteral("请选择另一个配置并设为默认。"));
    });
    connect(makeDefault_, &QPushButton::clicked, this, [this] {
        if (selected_ < 0) return;
        draft_.defaultId = draft_.profiles.at(selected_).id;
        error_->clear();
        refreshNames();
    });
    connect(name_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (selected_ < 0) return;
        draft_.profiles[selected_].name = text;
        refreshNames();
    });
    connect(base_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (selected_ < 0) return;
        auto& profile = draft_.profiles[selected_];
        if (text != profile.baseUrl && !profile.apiKey.isEmpty()) {
            resetKey();
            keyNote_->setText(QStringLiteral("服务地址已更改，原密钥已从此草稿清除。请重新填写新服务的密钥。"));
        }
        profile.baseUrl = text;
    });
    connect(model_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (selected_ < 0) return;
        draft_.profiles[selected_].model = text;
        refreshNames();
    });
    connect(key_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (selected_ < 0) return;
        draft_.profiles[selected_].apiKey = text;
        key_->setPlaceholderText(QStringLiteral("无需鉴权时留空"));
        clearKey_->setEnabled(!text.isEmpty());
        keyNote_->setText(text.isEmpty() ? QStringLiteral("未设置密钥。") : QStringLiteral("保存后使用新密钥。"));
    });
    connect(clearKey_, &QPushButton::clicked, this, &ModelSettingsDialog::resetKey);
    connect(context_, &QSpinBox::valueChanged, this, [this](int value) {
        if (selected_ >= 0) draft_.profiles[selected_].contextWindow = value;
    });
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(saveButton, &QPushButton::clicked, this, &ModelSettingsDialog::save);
    refreshNames();
    int row = draft_.profiles.isEmpty() ? -1 : 0;
    for (int i = 0; i < list_->count(); ++i)
        if (draft_.profiles.at(i).id == draft_.defaultId) row = i;
    list_->setCurrentRow(row);
    select(row);
    if (row < 0 && error_->text().isEmpty()) error_->setText(QStringLiteral("尚未配置服务，请点击“添加”。"));
}

void ModelSettingsDialog::refreshNames() {
    const QSignalBlocker lock(list_);
    while (list_->count() > draft_.profiles.size()) delete list_->takeItem(list_->count() - 1);
    for (int i = 0; i < draft_.profiles.size(); ++i) {
        if (i == list_->count()) list_->addItem(QString{});
        const auto& profile = draft_.profiles.at(i);
        auto text = profile.name.isEmpty() ? QStringLiteral("新服务") : profile.name;
        if (!profile.model.isEmpty()) text += QStringLiteral(" · ") + profile.model;
        if (profile.id == draft_.defaultId) text += QStringLiteral("   ✓ 默认");
        list_->item(i)->setText(text);
    }
    makeDefault_->setEnabled(selected_ >= 0 && draft_.profiles.at(selected_).id != draft_.defaultId);
}

void ModelSettingsDialog::select(int index) {
    selected_ = -1;
    const auto profile = draft_.profiles.value(index);
    form_->setEnabled(index >= 0);
    remove_->setEnabled(index >= 0);
    makeDefault_->setEnabled(index >= 0 && profile.id != draft_.defaultId);
    name_->setText(profile.name);
    model_->setText(profile.model);
    base_->setText(profile.baseUrl);
    context_->setValue(profile.contextWindow);
    key_->setText({});
    key_->setPlaceholderText(profile.apiKey.isEmpty() ? QStringLiteral("无需鉴权时留空") : QStringLiteral("已填写，输入可替换"));
    clearKey_->setEnabled(!profile.apiKey.isEmpty());
    keyNote_->setText(QStringLiteral("密钥仅用于所选服务。修改基础 URL 会清空此配置的密钥。"));
    selected_ = index;
}

void ModelSettingsDialog::resetKey() {
    if (selected_ < 0) return;
    draft_.profiles[selected_].apiKey.clear();
    key_->setText({});
    key_->setPlaceholderText(QStringLiteral("无需鉴权时留空"));
    clearKey_->setEnabled(false);
    keyNote_->setText(QStringLiteral("已从此草稿清除密钥。"));
}

void ModelSettingsDialog::save() {
    QString error;
    if (settings_.SaveModelSettings(draft_, error)) accept();
    else error_->setText(error.isEmpty() ? QStringLiteral("无法保存模型配置。") : error);
}
