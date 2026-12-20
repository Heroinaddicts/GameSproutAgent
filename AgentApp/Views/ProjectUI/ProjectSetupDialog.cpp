#include "ProjectSetupDialog.h"
#include "AdditionalDirectoriesField.h"
#include "DirectoryPicker.h"
#include "InputComposition.h"
#include "ModelProfileChoice.h"
#include "OutputDirectoryField.h"
#include "../../Modules/Shared/SessionDirectories.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QIcon>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>

namespace {
constexpr int setupHeight = 648;
QLabel* label(const QString& title, QWidget* buddy = nullptr) {
    auto* text = new QLabel(title);
    text->setObjectName("setupLabel");
    if (buddy) text->setBuddy(buddy);
    return text;
}
QLineEdit* field(const char* id, const QString& hint) {
    auto* edit = new QLineEdit;
    new InputComposition(edit);
    edit->setObjectName(id);
    edit->setPlaceholderText(hint);
    return edit;
}
}

class ChildSetupCard final : public QFrame {
public:
    ChildSetupCard(const IModelSettings* models, QWidget* parent) : QFrame(parent) {
        setObjectName("childSetupCard");
        auto* grid = new QGridLayout(this);
        grid->setContentsMargins(14, 10, 14, 12);
        grid->setColumnStretch(0, 2);
        grid->setColumnStretch(1, 3);
        name = field("childName", QStringLiteral("例如 Runtime"));
        name->setMaxLength(80);
        task = field("childDuty", QStringLiteral("例如负责运行时与接口开发"));
        remove = new QPushButton(QStringLiteral("移除"));
        remove->setObjectName("removeSetupChild");
        grid->addWidget(label(QStringLiteral("会话名称"), name), 0, 0);
        grid->addWidget(label(QStringLiteral("负责的任务"), task), 0, 1);
        grid->addWidget(remove, 0, 2, Qt::AlignRight);
        grid->addWidget(name, 1, 0);
        grid->addWidget(task, 1, 1, 1, 2);
        scopes = field("childScopes", QStringLiteral("可选择多个目录"));
        scopes->setReadOnly(true);
        choose = new QPushButton(QStringLiteral("选择目录…"));
        choose->setObjectName("chooseSetupScopes");
        grid->addWidget(label(QStringLiteral("职责目录"), choose), 2, 0);
        grid->addWidget(scopes, 3, 0, 1, 2);
        grid->addWidget(choose, 3, 2);
        model = new QComboBox;
        model->setObjectName("childModelProfile");
        model->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        ModelProfileChoice::populate(model, models);
        grid->addWidget(label(QStringLiteral("会话模型"), model), 4, 0);
        grid->addWidget(model, 5, 0, 1, 3);
    }
    void SetDirectories(const QStringList& selection) {
        directories = selection;
        scopes->setText(selection.join(QStringLiteral("  ·  ")));
        scopes->setCursorPosition(0);
        scopes->setToolTip(selection.join('\n'));
    }
    QComboBox* model;
    QLineEdit *name, *task, *scopes;
    QPushButton *remove, *choose;
    QStringList directories;
};

ProjectSetupDialog::ProjectSetupDialog(IProjectSetup& projects, const IModelSettings* models, QWidget* parent)
    : QDialog(parent), projects_(projects), models_(models) {
    setObjectName("projectSetupDialog");
    setWindowTitle(QStringLiteral("新建项目"));
    const auto available = screen()->availableGeometry().size();
    resize(qMin(624, available.width() - 32), qMin(setupHeight, available.height() - 80));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* title = new QLabel(QStringLiteral("新建项目"));
    title->setObjectName("setupTitle");
    title->setContentsMargins(24, 17, 24, 12);
    layout->addWidget(title);
    scroll_ = new QScrollArea;
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setWidgetResizable(true);
    scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* body = new QWidget;
    body->setObjectName("setupBody");
    auto* form = new QVBoxLayout(body);
    form->setContentsMargins(24, 4, 24, 12);
    form->setSpacing(7);
    root_ = field("setupRoot", QStringLiteral("输入项目目录的完整路径"));
    auto* browse = new QPushButton(QStringLiteral("选择目录…"));
    auto* pathRow = new QHBoxLayout;
    pathRow->addWidget(root_, 1);
    pathRow->addWidget(browse);
    form->addWidget(label(QStringLiteral("项目根目录"), root_));
    form->addLayout(pathRow);
    name_ = field("setupName", QStringLiteral("默认使用目录名"));
    name_->setMaxLength(80);
    form->addWidget(label(QStringLiteral("项目名称"), name_));
    form->addWidget(name_);
    additional_ = new AdditionalDirectoriesField(root_);
    form->addLayout(additional_);
    output_ = new OutputDirectoryField("projectOutputDirectory", "browseProjectOutputDirectory");
    form->addLayout(output_);
    form->addSpacing(4);
    auto* main = new QFrame;
    main->setObjectName("setupMain");
    auto* mainRow = new QHBoxLayout(main);
    auto* icon = new QLabel;
    icon->setPixmap(QIcon(":/workbench/lead.svg").pixmap(18, 18));
    mainRow->addWidget(icon);
    mainRow->addWidget(label(QStringLiteral("项目主会话")));
    mainScope_ = new QLabel(QStringLiteral("创建时自动生成"));
    mainScope_->setWordWrap(true);
    mainScope_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    mainRow->addWidget(mainScope_, 1);
    form->addWidget(main);
    mainModel_ = new QComboBox;
    mainModel_->setObjectName("mainModelProfile");
    mainModel_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    ModelProfileChoice::populate(mainModel_, models_);
    form->addWidget(label(QStringLiteral("主会话模型"), mainModel_));
    form->addWidget(mainModel_);
    auto* childTitle = new QHBoxLayout;
    childTitle->addWidget(label(QStringLiteral("子会话")));
    auto* optional = new QLabel(QStringLiteral("可选"));
    optional->setObjectName("setupHint");
    childTitle->addWidget(optional);
    childTitle->addStretch();
    auto* add = new QPushButton(QStringLiteral("＋ 添加子会话"));
    add->setObjectName("addSetupChild");
    childTitle->addWidget(add);
    form->addLayout(childTitle);
    children_ = new QVBoxLayout;
    children_->setContentsMargins(0, 0, 0, 0);
    form->addLayout(children_);
    form->addStretch();
    scroll_->setWidget(body);
    layout->addWidget(scroll_, 1);
    auto* footer = new QWidget;
    footer->setObjectName("setupFooter");
    auto* actions = new QVBoxLayout(footer);
    actions->setContentsMargins(24, 10, 24, 14);
    error_ = new QLabel;
    error_->setObjectName("setupError");
    error_->setTextFormat(Qt::PlainText);
    error_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    error_->setWordWrap(true);
    error_->hide();
    actions->addWidget(error_);
    auto* buttons = new QHBoxLayout;
    buttons->addStretch();
    auto* cancel = new QPushButton(QStringLiteral("取消"));
    auto* create = new QPushButton(QStringLiteral("创建项目"));
    create->setObjectName("confirmProject");
    create->setDefault(true);
    buttons->addWidget(cancel);
    buttons->addWidget(create);
    actions->addLayout(buttons);
    layout->addWidget(footer);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(create, &QPushButton::clicked, this, [this, create, cancel]{ Save(create, cancel); });
    connect(add, &QPushButton::clicked, this, [this]{ AddChild(); });
    connect(browse, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getExistingDirectory(this, QStringLiteral("选择项目根目录"), root_->text(),
            QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
        if (!path.isEmpty()) root_->setText(QDir::toNativeSeparators(path));
    });
    connect(name_, &QLineEdit::textChanged, error_, &QWidget::hide);
    additional_->ClearErrorOnChange(error_);
    connect(output_->edit, &QLineEdit::textChanged, error_, &QWidget::hide);
    connect(root_, &QLineEdit::textChanged, this, [this](const QString& text) {
        output_->SetRoot(text);
        const auto path = QDir::fromNativeSeparators(text.trimmed());
        // Keep the selected drive letter. Do not query a share on every keystroke.
        const auto scope = QDir::isAbsolutePath(path) && !path.startsWith("//") && !path.startsWith(':') &&
                           !path.split('/').contains("..") ? QDir::cleanPath(path) : QString{};
        QString suggestion;
        if (!text.trimmed().isEmpty()) {
            const QDir dir(QDir::cleanPath(path));
            suggestion = dir.isRoot() ? QDir::toNativeSeparators(dir.absolutePath()) : dir.dirName();
        }
        if (name_->text().isEmpty() || name_->text() == suggestedName_) name_->setText(suggestion);
        suggestedName_ = suggestion;
        mainScope_->setText(!scope.isEmpty() ? QStringLiteral("默认在项目根目录工作 · 创建时自动生成") : QStringLiteral("创建时自动生成"));
        mainScope_->setToolTip(QDir::toNativeSeparators(scope));
        error_->hide();
        if (scope != scopeRoot_) {
            scopeRoot_ = scope;
            for (auto* card : cards_) card->SetDirectories({});
        }
    });
    root_->setFocus();
}

void ProjectSetupDialog::AddChild() {
    auto* card = new ChildSetupCard(models_, scroll_->widget());
    cards_.append(card);
    children_->addWidget(card);
    const int desiredHeight = setupHeight + int(cards_.size()) * (card->sizeHint().height() + children_->spacing());
    resize(width(), qMax(height(), qMin(desiredHeight, screen()->availableGeometry().height() - 80)));
    connect(card->name, &QLineEdit::textChanged, error_, &QWidget::hide);
    connect(card->task, &QLineEdit::textChanged, error_, &QWidget::hide);
    connect(card->scopes, &QLineEdit::textChanged, error_, &QWidget::hide);
    connect(card->remove, &QPushButton::clicked, this, [this, card] {
        cards_.removeOne(card);
        error_->hide();
        card->hide();
        card->deleteLater();
    });
    connect(card->choose, &QPushButton::clicked, this, [this, card] { ChooseDirectories(card); });
    card->name->setFocus();
    QTimer::singleShot(0, card, [this, card] { scroll_->ensureWidgetVisible(card); });
}

void ProjectSetupDialog::ChooseDirectories(ChildSetupCard* card) {
    const auto drive = ProjectFileAccess::DriveBinding::forPath(scopeRoot_);
    QString error, root;
    if (!drive.available() || !SessionDirectories::checkRoot(scopeRoot_, drive, drive.identity(), error, &root)) {
        error_->setText(error.isEmpty() ? QStringLiteral("请先选择可访问的项目根目录。") : error);
        error_->show();
        root_->setFocus();
        return;
    }
    auto* picker = new DirectoryPicker(root, card->directories, this);
    picker->setAttribute(Qt::WA_DeleteOnClose);
    connect(picker, &QDialog::accepted, card, [card, picker] { card->SetDirectories(picker->directories); });
    picker->open();
}

void ProjectSetupDialog::Save(QPushButton* create, QPushButton* cancel) {
    ProjectSetup setup{root_->text().trimmed(), name_->text().trimmed(),
        {}, mainModel_->currentData().toString(), output_->edit->text().trimmed(), additional_->Directories()};
    for (const auto* card : cards_)
        setup.children.append({card->name->text(), card->task->text(), card->directories, card->model->currentData().toString()});
    output_->Submit(this, projects_, {}, std::move(setup), error_, create, cancel);
}
