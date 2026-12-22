#include "ModelSettingsDialog.h"
#include "Widgets.h"
#include "InputComposition.h"

#include <QFormLayout>
#include <QJsonArray>
#include <QListWidget>
#include <QPointer>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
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
    auto* hint = label("muted");
    hint->setWordWrap(true);
    layout->addWidget(hint);
    const auto updateHint = [this,hint] {
        const auto saved = settings_.ModelSettings();
        const bool detached = std::any_of(saved.profiles.cbegin(),saved.profiles.cend(),[this](const auto& previous) {
            return std::none_of(draft_.profiles.cbegin(),draft_.profiles.cend(),[&previous](const auto& draft) {
                return previous.id == draft.id && QUrl(previous.baseUrl).matches(
                    QUrl(draft.baseUrl.trimmed(),QUrl::StrictMode), QUrl::StripTrailingSlash);
            });
        });
        hint->setText(QStringLiteral("保存时会向 Codex 核对配置，确认成功后才更新本机设置。") +
                      (detached ? QStringLiteral("移除服务或更改地址后，相关会话仍可查看历史，但无法再用原服务继续。")
                                : QStringLiteral("仅修改模型时由 Codex 核对会话设置。更换密钥或上下文配置后需重新核对服务。")));
    };
    updateHint();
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
    base_ = field("modelBaseUrl", QStringLiteral("Responses API 基础地址，如 https://example.com/v1"));
    model_ = field("modelId", QStringLiteral("服务提供的模型 ID"));
    fetchModels_ = button("modelReadCatalog", QStringLiteral("从 Codex 读取模型"));
    auto* modelLine = new QHBoxLayout;
    modelLine->addWidget(model_,1);
    modelLine->addWidget(fetchModels_);
    auto* privacy = label("muted", QStringLiteral("点击读取时，Codex 可能联网访问已保存的服务。候选项可能来自预置目录，也可手动输入模型 ID。"));
    privacy->setWordWrap(true);
    catalog_ = choices("modelCatalog", QStringLiteral("Codex 模型候选项"));
    catalog_->setPlaceholderText(QStringLiteral("选择候选项后填入上方模型 ID"));
    catalogStatus_ = label("modelCatalogStatus");
    catalogStatus_->setWordWrap(true);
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
    form->addRow(QStringLiteral("模型 ID"), modelLine);
    form->addRow(privacy);
    form->addRow(catalog_);
    form->addRow(catalogStatus_);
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
        if (draft_.profiles.size() == 1) draft_.defaultId = profile.id;
        refreshNames();
        list_->setCurrentRow(list_->count() - 1);
        name_->setFocus();
    });
    connect(remove_, &QPushButton::clicked, this, [this,updateHint] {
        if (selected_ < 0) return;
        const auto row = selected_;
        if (draft_.profiles.takeAt(row).id == draft_.defaultId) draft_.defaultId.clear();
        updateHint();
        select(-1);
        refreshNames();
        list_->setCurrentRow(qMin(row, list_->count() - 1));
        select(list_->currentRow());
        if (draft_.defaultId.isEmpty()) error_->setText(QStringLiteral("请选择另一个配置并设为默认。"));
    });
    connect(makeDefault_, &QPushButton::clicked, this, [this] {
        if (selected_ < 0) return;
        resetCatalog();
        draft_.defaultId = draft_.profiles.at(selected_).id;
        error_->clear();
        refreshNames();
    });
    connect(name_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (selected_ < 0) return;
        resetCatalog();
        draft_.profiles[selected_].name = text;
        refreshNames();
    });
    connect(base_, &QLineEdit::textChanged, this, [this,updateHint](const QString& text) {
        if (selected_ < 0) return;
        resetCatalog();
        auto& profile = draft_.profiles[selected_];
        if (text != profile.baseUrl && !profile.apiKey.isEmpty()) {
            resetKey();
            keyNote_->setText(QStringLiteral("服务地址已更改，原密钥已从此草稿清除。请重新填写新服务的密钥。"));
        }
        profile.baseUrl = text;
        updateHint();
    });
    connect(model_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (selected_ < 0) return;
        draft_.profiles[selected_].model = text;
        refreshNames();
    });
    connect(key_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (selected_ < 0) return;
        resetCatalog();
        draft_.profiles[selected_].apiKey = text;
        key_->setPlaceholderText(QStringLiteral("无需鉴权时留空"));
        clearKey_->setEnabled(!text.isEmpty());
        keyNote_->setText(text.isEmpty() ? QStringLiteral("未设置密钥。") : QStringLiteral("保存后使用新密钥。"));
    });
    connect(clearKey_, &QPushButton::clicked, this, &ModelSettingsDialog::resetKey);
    connect(context_, &QSpinBox::valueChanged, this, [this](int value) {
        if (selected_ < 0) return;
        resetCatalog();
        draft_.profiles[selected_].contextWindow = value;
    });
    connect(fetchModels_, &QPushButton::clicked, this, &ModelSettingsDialog::readModels);
    connect(catalog_, &QComboBox::activated, this, [this](int row) {
        if (row >= 0) model_->setText(catalog_->itemData(row).toString());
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
    resetCatalog();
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
    resetCatalog();
    draft_.profiles[selected_].apiKey.clear();
    key_->setText({});
    key_->setPlaceholderText(QStringLiteral("无需鉴权时留空"));
    clearKey_->setEnabled(false);
    keyNote_->setText(QStringLiteral("已从此草稿清除密钥。"));
}

void ModelSettingsDialog::resetCatalog() {
    ++catalogRequest_;
    fetchModels_->setEnabled(true);
    catalog_->clear();
    catalog_->hide();
    catalogStatus_->hide();
}

void ModelSettingsDialog::readModels() {
    if (selected_ < 0) return;
    resetCatalog();
    catalogStatus_->show();
    const auto& draft = draft_.profiles.at(selected_);
    const auto saved = settings_.ModelSettings();
    if (!saved.profiles.contains(draft) || saved.defaultId != draft_.defaultId) {
        catalogStatus_->setText(QStringLiteral("请先保存服务设置，再重新打开此窗口读取模型。"));
        return;
    }
    fetchModels_->setEnabled(false);
    catalogStatus_->setText(QStringLiteral("正在从 Codex 读取模型候选项…"));
    settings_.ListModels(draft.id, [guard = QPointer<ModelSettingsDialog>(this), request = catalogRequest_]
                         (QJsonObject reply, QString error) {
        if (!guard || request != guard->catalogRequest_) return;
        guard->fetchModels_->setEnabled(true);
        if (!error.isEmpty()) {
            guard->catalogStatus_->setText(error);
            return;
        }
        auto* list = guard->catalog_;
        for (const auto& value : reply.value("data").toArray()) {
            const auto row = value.toObject();
            const auto model = row.value("model").toString();
            const auto name = row.value("displayName").toString().simplified();
            list->addItem(name.isEmpty() || name == model ? model : name + QStringLiteral(" · ") + model, model);
        }
        list->setCurrentIndex(-1);
        list->setVisible(list->count() > 0);
        QString status = list->count() ? QStringLiteral("Codex 返回了 %1 个候选项。请核对当前服务实际支持的模型 ID。").arg(list->count())
                                      : QStringLiteral("Codex 未返回候选项，可手动输入模型 ID。");
        const auto caps = reply.value("defaultCapabilities").toObject();
        if (!caps.isEmpty()) {
            const auto supported = [](bool yes) { return yes ? QStringLiteral("支持") : QStringLiteral("不支持"); };
            status += QStringLiteral("\n据 Codex 报告，默认服务%1图像生成，%2联网搜索。")
                .arg(supported(caps.value("imageGeneration").toBool()), supported(caps.value("webSearch").toBool()));
        }
        guard->catalogStatus_->setText(status);
    });
}

void ModelSettingsDialog::save() {
    if (!isEnabled()) return;
    resetCatalog();
    setEnabled(false);
    error_->setText(QStringLiteral("正在向 Codex 核对模型服务，请稍候…"));
    const auto finish = [guard=QPointer<ModelSettingsDialog>(this)](const QString& error) {
        if (!guard) return;
        guard->setEnabled(true);
        if (error.isEmpty()) guard->accept();
        else guard->error_->setText(error);
    };
    QString error;
    if (!settings_.SaveModelSettings(draft_,error,finish))
        finish(error.isEmpty() ? QStringLiteral("无法保存模型配置。") : error);
}
