/**
 * @file mainwindow.cpp
 * @brief MainWindowの設定編集、辞書、Zenzai管理実装を定義する
 *
 * ヘッダで宣言したMainWindow APIの実装と、この翻訳単位だけで使う辞書品詞およびdirty状態用の補助処理を配置する
 */

#include <qlabel.h>
#include <qnamespace.h>
#include <QAbstractButton>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMenu>
#include <QMessageBox>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QRadioButton>
#include <QEventLoop>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QScrollBar>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "mainwindow.h"
#include "zenzai_family_row.h"
#include "./ui_mainwindow.h"
#include "config_definitions.h"
#include "async_server_call.h"
#include "config_macros.h"
#include "constants.h"
#include "constants.h.in"
#include "learninghistorydialog.h"
#include "keysequence_util.h"
#include "serverconnector.h"
#include "userdict_model.h"
#include "zenzai_dialog_selection.h"
#include "zenzai_download_validation.h"
#include "zenzai_models.h"

namespace {

class OverrideCursorGuard {
   public:
    OverrideCursorGuard() { QApplication::setOverrideCursor(Qt::WaitCursor); }
    ~OverrideCursorGuard() { QApplication::restoreOverrideCursor(); }
};

/**
 * @brief 現在チェックされている系列/バリアントを返す
 * @param group 系列ごとのラジオボタンを束ねるボタングループ
 * @return チェック中の選択。未チェックならnullopt
 */
std::optional<ZenzaiDialogSelection> currentZenzaiDialogSelection(QButtonGroup* group) {
    if (!group || !group->checkedButton()) {
        return std::nullopt;
    }

    const int familyIndex = group->id(group->checkedButton());
    ZenzaiFamilyRow* row = qobject_cast<ZenzaiFamilyRow*>(group->checkedButton()->parentWidget());
    if (!row || familyIndex < 0) {
        return std::nullopt;
    }

    return ZenzaiDialogSelection{familyIndex, row->variantIndex()};
}

void clearZenzaiDialogSelection(QButtonGroup* group) {
    if (!group || !group->checkedButton()) {
        return;
    }
    group->setExclusive(false);
    group->checkedButton()->setChecked(false);
    group->setExclusive(true);
}

/**
 * @brief 品詞トークンを翻訳済みの表示名へ変換する
 * @param pos 正規化済みの品詞トークン
 * @return ユーザ辞書表と編集コンボボックスに表示する名前
 * @internal nounと未知値は固有名詞の表示へ対応付ける
 */
QString posToDisplay(const QString& pos) {
    if (pos == QStringLiteral("person")) return QCoreApplication::translate("MainWindow", "人名");
    if (pos == QStringLiteral("place")) return QCoreApplication::translate("MainWindow", "地名");
    if (pos == QStringLiteral("verb")) return QCoreApplication::translate("MainWindow", "動詞");
    return QCoreApplication::translate("MainWindow", "固有名詞");
}

/**
 * @section zenzai_download_catalog Zenzaiダウンロードカタログ
 * @brief モデル一覧は、zenzai_models.hの固定カタログを利用する
 * @internal ダウンロード前にユーザが選択し、SHA256を完了時に照合する
 */
// GUIがダウンロードできるZenzai GGUFモデルのカタログ
// 推奨モデルを先頭に並べ、ダウンロード前に選択ダイアログで任意のエントリを選択する。
//
// sha256はurlからダウンロードしたファイルのSHA256 (実バイトから計算した値であり、HuggingFace LFSのoidではない)
// isLegacyGenは、インストール時に「更新」警告を表示すべき既知の旧世代モデルに設定する
// 現行世代の非推奨バリアント (例: xsmall) は、推奨の既定値でなくても警告を表示しない

/**
 * @brief 有効入力テーブルまたはキーマップ一覧を構造的JSON状態へ変換する
 * @param list 有効項目を順序付きで保持する一覧
 * @return 項目名と組み込みフラグから成るJSON配列
 * @internal uiStateKeyのdirty比較で区切り文字衝突を避けるために使用する
 */
QJsonArray enabledListState(const QListWidget* list) {
    QJsonArray entries;
    for (int i = 0; i < list->count(); ++i) {
        const QListWidgetItem* item = list->item(i);
        QJsonArray entry;
        entry.append(item->data(Qt::UserRole).toString());
        entry.append(item->data(Qt::UserRole + 1).toBool());
        entries.append(entry);
    }
    return entries;
}

/** @brief 警告表示の外枠に付けるobjectName (除去時の識別にも使う) */
const QString kWarningBannerObjectName = QStringLiteral("hazkeyWarningBanner");

/**
 * @brief 色の相対輝度を返す (WCAG 2の定義)
 * @param color 対象の色
 * @return 0 (黒) 〜 1 (白) の相対輝度
 */
double relativeLuminance(const QColor& color) {
    const auto channel = [](double value) {
        return value <= 0.03928 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(color.redF()) + 0.7152 * channel(color.greenF()) + 0.0722 * channel(color.blueF());
}

/**
 * @brief 2色のコントラスト比を返す (WCAG 2の定義)
 * @param first 1つ目の色
 * @param second 2つ目の色
 * @return 1 〜 21 のコントラスト比
 */
double contrastRatio(const QColor& first, const QColor& second) {
    const double a = relativeLuminance(first);
    const double b = relativeLuminance(second);
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

/**
 * @brief 見つからない項目の文字色を、一覧の背景に合わせて返す
 * @param palette 一覧に適用されているパレット
 * @return 暗い赤と明るい赤のうち背景との差が大きい方
 * @note どちらも背景との差が4.5:1に届かないときは、テーマの文字色を返す
 */
QColor notFoundItemColor(const QPalette& palette) {
    const QColor base = palette.color(QPalette::Base);
    const QColor darkRed(0xc0, 0x00, 0x00);
    const QColor lightRed(0xff, 0x80, 0x80);
    const QColor red = contrastRatio(darkRed, base) >= contrastRatio(lightRed, base) ? darkRed : lightRed;
    return contrastRatio(red, base) >= 4.5 ? red : palette.color(QPalette::Text);
}

}  // namespace

MainWindow::MainWindow(QWidget* parent)
    : QWidget(parent),
      ui_(new Ui::MainWindow),
      server_(ServerConnector()),
      isUpdatingFromAdvanced_(false),
      isLoadingConfig_(false),
      networkManager_(new QNetworkAccessManager(this)),
      currentDownload_(nullptr),
      downloadProgressDialog_(nullptr) {
    ui_->setupUi(this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    // 確定取消・全角の直接入力・候補の固定の解除の各ホットキーは1つのキーの組み合わせのみを受け付ける
    // (setMaximumSequenceLength は Qt 6.5 で追加されたため、それ未満では他のホットキー欄と同じ挙動になる)
    ui_->undoCommitHotkey->setMaximumSequenceLength(1);
    ui_->fullwidthDirectHotkey->setMaximumSequenceLength(1);
    ui_->unpinCandidateHotkey->setMaximumSequenceLength(1);
#endif

    // 入力テーブル設定のモード切替タブを均等幅にする
    ui_->inputTableConfigModeTabWidget->tabBar()->setExpanding(true);

    // 組版引用符はキーの割り当てが固定なので、項目ツールチップで対応を説明する
    ui_->quotationStyle->setItemData(
        1,
        tr("Fixed assignment: \" becomes ”, ' becomes ’, ` becomes ‘.\n"
           "Opening and closing quotes are not switched automatically.\n"
           "“ is chosen from the conversion candidates of ”."),
        Qt::ToolTipRole);

    // [リセット]ボタンでサーバ提供の既定設定をプレビューする
    QPushButton* resetButton = ui_->dialogButtonBox->button(QDialogButtonBox::Reset);
    if (resetButton) {
        resetButton->setText(tr("Reset"));
        QIcon reloadIcon = QApplication::style()->standardIcon(QStyle::SP_BrowserReload);
        resetButton->setIcon(reloadIcon);
    }

    // バージョン表示を設定する
    QString hazkeyVersionText =
        QString(
            "<html><head/><body><p><span "
            "style=\"font-size:16pt\">%1</span></p></body></html>")
            .arg(HAZKEY_VERSION_STR);
    ui_->aboutHazkeyTitleVersionText->setText(hazkeyVersionText);

    // ユーザ辞書タブを初期化する
    setupUserDict();

    // UIシグナルを接続する
    connectSignals();

    // 入力テーブル一覧を初期化する
    setupInputTableLists();

    // キーマップ一覧を初期化する
    setupKeymapLists();

    // 必要に応じて旧形式Zenzaiモデルを移行する
    ZenzaiModelManager::migrateLegacyModel();

    // 設定を読み込む
    if (!loadCurrentConfig()) {
        // 設定読込に失敗した場合はUI要素を無効化する
        setEnabled(false);
        QMessageBox::critical(
            this, tr("Configuration Error"),
            tr("Failed to load configuration. Please check your "
               "connection to the hazkey-community-server."));
    }
}

void MainWindow::setConfigLoading(bool loading) {
    isLoadingConfig_ = loading;
}

QPushButton* MainWindow::applyButton() const {
    if (!ui_->dialogButtonBox) {
        return nullptr;
    }
    return ui_->dialogButtonBox->button(QDialogButtonBox::Apply);
}

// UIが現在表す通常設定を漏れなく表す正規キーを構築する
// Profile由来の全コントロールと有効な入力テーブル/キーマップの順序付き状態を含む
// 保存済み基準値との比較で未保存の編集有無を検出するために使用する
//
// 状態はコンパクトなJSON文書として直列化する
// JSONの文字列エスケープにより構造的な符号化になるため、ユーザ入力の任意テキスト (プロファイルのテキスト欄やカスタムのテーブル/キーマップ名) が、
// 場当たり的な区切り文字連結のようにフィールド間で衝突することはない
QString MainWindow::uiStateKey() const {
    QJsonObject state;

    state.insert("autoConvertMode", ui_->autoConvertion->currentIndex());
    state.insert("auxiliaryText", ui_->auxiliaryText->currentIndex());
    state.insert("suggestionList", ui_->suggestionList->currentIndex());
    state.insert("candidateDigitKeyAction", ui_->candidateDigitKeyAction->currentIndex());
    state.insert("kanaDigitRowInput", ui_->kanaDigitRowInput->isChecked());
    // テンキーは2つのウィジェットの生の値ではなく実効値を記録する (素通り中のコンボ変更を未保存扱いにしない)
    state.insert("keypadInputMode",
                 static_cast<int>(ConfigDefs::KeypadInputMode::getFromUi(
                     ui_->keypadPassthrough, ui_->keypadWidth)));
    state.insert("numSuggestion", ui_->numSuggestion->value());
    state.insert("autoConvertMinChars", ui_->autoConvertMinChars->value());
    state.insert("numCandidatesPerPage", ui_->numCandidatesPerPage->value());
    state.insert("zenzaiInferenceLimit", ui_->zenzaiInferenceLimit->value());
    state.insert("zenzaiGpuKeepaliveSeconds", ui_->zenzaiGpuKeepaliveSeconds->value());
    state.insert("useHistory", ui_->useHistory->isChecked());
    state.insert("stopStoreNewHistory", ui_->stopStoreNewHistory->isChecked());
    state.insert("useProfileIndependentHistory", ui_->useProfileIndependentHistory->isChecked());
    state.insert("useRichSuggestion", ui_->useRichSuggestion->isChecked());
    state.insert("useRichCandidates", ui_->useRichCandidates->isChecked());
    state.insert("enableZenzai", ui_->enableZenzai->isChecked());
    state.insert("zenzaiContextualConversion", ui_->zenzaiContextualConversion->isChecked());
    state.insert("zenzaiRightContext", ui_->zenzaiRightContext->isChecked());
    state.insert("zenzaiAlignmentSeparator", ui_->zenzaiAlignmentSeparator->isChecked());
    state.insert("zenzaiCpuTiledMatmul", ui_->zenzaiCpuTiledMatmul->isChecked());
    state.insert("zenzaiGpuKeepalive", ui_->zenzaiGpuKeepalive->isChecked());
    state.insert("nagamochiCorrectionHistory", ui_->nagamochiCorrectionHistory->isChecked());
    state.insert("nagamochiUserDictionaryHistory",
                 ui_->nagamochiUserDictionaryHistory->isChecked());
    state.insert("useZenzaiCustomWeight", ui_->useZenzaiCustomWeight->isChecked());
    state.insert("useUserDict", ui_->useUserDict->isChecked());
    state.insert("halfwidthKatakanaConversion", ui_->halfwidthKatakanaConversion->isChecked());
    state.insert("extendedEmojiConversion", ui_->extendedEmojiConversion->isChecked());
    state.insert("symbolConversion", ui_->symbolConversion->isChecked());
    state.insert("useAddressDict", ui_->useAddressDict->isChecked());
    state.insert("useEngineeringDict", ui_->useEngineeringDict->isChecked());
    state.insert("usePostalCodeConversion", ui_->usePostalCodeConversion->isChecked());
    state.insert("useTypoCorrection", ui_->useTypoCorrection->isChecked());
    state.insert("commaSeparatedNumCoversion", ui_->commaSeparatedNumCoversion->isChecked());
    state.insert("calendarConversion", ui_->calendarConversion->isChecked());
    state.insert("timeConversion", ui_->timeConversion->isChecked());
    state.insert("mailDomainConversion", ui_->mailDomainConversion->isChecked());
    state.insert("unicodeCodePointConversion", ui_->unicodeCodePointConversion->isChecked());
    state.insert("romanTypographyConversion", ui_->romanTypographyConversion->isChecked());
    state.insert("hazkeyVersionConversion", ui_->hazkeyVersionConversion->isChecked());
    state.insert("relativeDateConversion", ui_->relativeDateConversion->isChecked());
    state.insert("submodeEntryPointChars", ui_->submodeEntryPointChars->text());
    state.insert("zenzaiUserPlofile", ui_->zenzaiUserPlofile->text());
    state.insert("zenzaiTopic", ui_->zenzaiTopic->text());
    state.insert("zenzaiStyle", ui_->zenzaiStyle->text());
    state.insert("zenzaiPreference", ui_->zenzaiPreference->text());
    state.insert("zenzaiWeightPath", ui_->zenzaiWeightPath->text());
    state.insert("liveConvertHotkey", ui_->liveConvertHotkey->keySequence().toString());
    state.insert("deleteLearningHotkey", ui_->deleteLearningHotkey->keySequence().toString());
    state.insert("acceptPredictionHotkey", ui_->acceptPredictionHotkey->keySequence().toString());
    state.insert("unpinCandidateHotkey", ui_->unpinCandidateHotkey->keySequence().toString());
    state.insert("zenzaiToggleHotkey", ui_->zenzaiToggleHotkey->keySequence().toString());
    state.insert("kanaCycleHotkey", ui_->kanaCycleHotkey->keySequence().toString());
    state.insert("fullwidthDirectHotkey", ui_->fullwidthDirectHotkey->keySequence().toString());
    state.insert("undoCommitHotkey", ui_->undoCommitHotkey->keySequence().toString());
    state.insert("zenzaiBackendDevice", ui_->zenzaiBackendDevice->currentData().toString());
    // 有効な入力テーブルを順序付きで格納する (名前+組込フラグ)
    state.insert("enabledTables", enabledListState(ui_->enabledTableList));
    // 有効なキーマップを順序付きで格納する (名前+組込フラグ)
    state.insert("enabledKeymaps", enabledListState(ui_->enabledKeymapList));

    return QString::fromUtf8(QJsonDocument(state).toJson(QJsonDocument::Compact));
}

void MainWindow::updateBaseline() {
    baselineKey_ = uiStateKey();
}

void MainWindow::recomputeDirtyState() {
    // 設定からUIへ値を流し込んでいる間は、プログラムによる変更をユーザの未保存編集として扱わない
    if (isLoadingConfig_) {
        return;
    }

    const bool dirty = (uiStateKey() != baselineKey_);

    if (QPushButton* apply = applyButton()) {
        apply->setEnabled(dirty);
    }
}

void MainWindow::connectSignals() {
    // ダイアログボタンを接続する
    // [OK]ボタンは、単一のclicked → onButtonClicked経路にのみ接続して、最大1回の保存だけが起きるようにする
    // QDialogButtonBox::acceptedシグナルは意図的にここでは接続しない
    connect(ui_->dialogButtonBox, &QDialogButtonBox::clicked, this, &MainWindow::onButtonClicked);

    // [リセット]ボタンを接続する
    QPushButton* resetButton = ui_->dialogButtonBox->button(QDialogButtonBox::Reset);
    if (resetButton) {
        connect(resetButton, &QPushButton::clicked, this, &MainWindow::onResetConfiguration);
    }

    connect(ui_->useHistory, &QCheckBox::toggled, this, &MainWindow::onUseHistoryToggled);
    connect(ui_->keypadPassthrough, &QCheckBox::toggled, this, &MainWindow::onKeypadPassthroughToggled);
    connect(ui_->useZenzaiCustomWeight, &QCheckBox::toggled, this, &MainWindow::onUseZenzaiCustomWeightToggled);
    connect(ui_->browseZenzaiWeightPath, &QPushButton::clicked, this, &MainWindow::onBrowseZenzaiWeightPath);
    connect(ui_->useUserDict, &QCheckBox::toggled, this, &MainWindow::onUseUserDictToggled);

    // 入力テーブル管理ボタンを接続する
    connect(ui_->enableTable, &QToolButton::clicked, this, &MainWindow::onEnableTable);
    connect(ui_->disableTable, &QToolButton::clicked, this, &MainWindow::onDisableTable);
    connect(ui_->tableMoveUp, &QToolButton::clicked, this, &MainWindow::onTableMoveUp);
    connect(ui_->tableMoveDown, &QToolButton::clicked, this, &MainWindow::onTableMoveDown);

    // 一覧の選択変更をボタン状態の更新につなげる
    connect(ui_->enabledTableList, &QListWidget::itemSelectionChanged, this, &MainWindow::onEnabledTableSelectionChanged);
    connect(ui_->availableTableList, &QListWidget::itemSelectionChanged, this, &MainWindow::onAvailableTableSelectionChanged);

    // キーマップ管理ボタンを接続する
    connect(ui_->enableKeymap, &QToolButton::clicked, this, &MainWindow::onEnableKeymap);
    connect(ui_->disableKeymap, &QToolButton::clicked, this, &MainWindow::onDisableKeymap);
    connect(ui_->keymapMoveUp, &QToolButton::clicked, this, &MainWindow::onKeymapMoveUp);
    connect(ui_->keymapMoveDown, &QToolButton::clicked, this, &MainWindow::onKeymapMoveDown);

    // キーマップ一覧の選択変更をボタン状態の更新につなげる
    connect(ui_->enabledKeymapList, &QListWidget::itemSelectionChanged, this, &MainWindow::onEnabledKeymapSelectionChanged);
    connect(ui_->availableKeymapList, &QListWidget::itemSelectionChanged, this, &MainWindow::onAvailableKeymapSelectionChanged);

    // Basicタブの入力形式変更を接続する
    connect(ui_->mainInputStyle,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onBasicInputStyleChanged);
    connect(ui_->punctuationStyle,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onBasicSettingChanged);
    connect(ui_->numberStyle,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onBasicSettingChanged);
    connect(ui_->commonSymbolStyle,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onBasicSettingChanged);
    connect(ui_->quotationStyle,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onBasicSettingChanged);
    connect(ui_->bracketStyle,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onBasicSettingChanged);
    connect(ui_->spaceStyleLabel,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onBasicSettingChanged);

    // サブモード入口文字の変更をBasicタブとの同期につなげる
    connect(ui_->submodeEntryPointChars, &QLineEdit::textChanged, this, &MainWindow::onSubmodeEntryChanged);

    // 特殊変換ボタンを接続する
    connect(ui_->checkAllConversion, &QPushButton::clicked, this, &MainWindow::onCheckAllConversion);
    connect(ui_->uncheckAllConversion, &QPushButton::clicked, this, &MainWindow::onUncheckAllConversion);

    // 学習データ消去ボタンを接続する
    connect(ui_->clearLearningData, &QPushButton::clicked, this, &MainWindow::onClearLearningData);
    connect(ui_->selectiveLearningHistory, &QPushButton::clicked, this, &MainWindow::onSelectiveLearningHistory);

    // Zenzaiモデル管理ボタンを接続する
    connect(ui_->manageZenzaiModels, &QPushButton::clicked, this, &MainWindow::onDownloadZenzaiModel);

    // ユーザ辞書ボタンとテーブルシグナルを接続する
    connect(ui_->userDictNewEntry, &QPushButton::clicked, this, &MainWindow::onUserDictAdd);
    connect(ui_->userDictDeleteEntry, &QPushButton::clicked, this, &MainWindow::onUserDictDelete);
    connect(ui_->userDictImport, &QPushButton::clicked, this, &MainWindow::onUserDictImport);
    connect(ui_->userDictExport, &QPushButton::clicked, this, &MainWindow::onUserDictExport);
    connect(ui_->userDictTable, &QTableWidget::itemSelectionChanged, this, &MainWindow::onUserDictSelectionChanged);
    connect(ui_->userDictTable, &QTableWidget::itemDoubleClicked, this, [this](QTableWidgetItem*) { onUserDictEdit(); });

    // 通常設定の未保存編集を追跡し、UIが保存済み基準値と異なる間だけ[Apply]ボタンを有効化する
    // プログラムによる流し込みは、recomputeDirtyState()内でisLoadingConfig_ により抑止される
    connect(ui_->autoConvertion,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->auxiliaryText,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->suggestionList,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->candidateDigitKeyAction,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { recomputeDirtyState(); });
    // 素通りの間の選択変更は実効値を変えないため、uiStateKey()の比較で未保存扱いにならない
    connect(ui_->keypadWidth,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->zenzaiBackendDevice,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) {
                updateGpuKeepaliveUi();
                recomputeDirtyState();
            });

    connect(ui_->numSuggestion,
            QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->autoConvertMinChars,
            QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->numCandidatesPerPage,
            QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->zenzaiInferenceLimit,
            QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this](int) { recomputeDirtyState(); });
    connect(ui_->zenzaiGpuKeepaliveSeconds,
            QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this](int) { recomputeDirtyState(); });

    connect(ui_->stopStoreNewHistory, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->useProfileIndependentHistory, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->useRichSuggestion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->kanaDigitRowInput, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->useRichCandidates, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->enableZenzai, &QCheckBox::toggled, this,
            [this](bool) {
                updateCandidatePinHotkeysUi();
                recomputeDirtyState();
            });
    connect(ui_->zenzaiContextualConversion, &QCheckBox::toggled, this,
            [this](bool) {
                updateRightContextUi();
                recomputeDirtyState();
            });
    connect(ui_->zenzaiRightContext, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->zenzaiAlignmentSeparator, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->zenzaiCpuTiledMatmul, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->zenzaiGpuKeepalive, &QCheckBox::toggled, this,
            [this](bool) {
                updateGpuKeepaliveUi();
                recomputeDirtyState();
            });
    connect(ui_->nagamochiCorrectionHistory, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->nagamochiUserDictionaryHistory, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->halfwidthKatakanaConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->extendedEmojiConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->symbolConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->useAddressDict, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->useEngineeringDict, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->usePostalCodeConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->useTypoCorrection, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->commaSeparatedNumCoversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->calendarConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->timeConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->mailDomainConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->unicodeCodePointConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->romanTypographyConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->hazkeyVersionConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });
    connect(ui_->relativeDateConversion, &QCheckBox::toggled, this,
            [this](bool) { recomputeDirtyState(); });

    connect(ui_->zenzaiUserPlofile, &QLineEdit::textChanged, this,
            [this](const QString&) { recomputeDirtyState(); });
    connect(ui_->zenzaiTopic, &QLineEdit::textChanged, this,
            [this](const QString&) { recomputeDirtyState(); });
    connect(ui_->zenzaiStyle, &QLineEdit::textChanged, this,
            [this](const QString&) { recomputeDirtyState(); });
    connect(ui_->zenzaiPreference, &QLineEdit::textChanged, this,
            [this](const QString&) { recomputeDirtyState(); });
    connect(ui_->zenzaiWeightPath, &QLineEdit::textChanged, this,
            [this](const QString&) {
                updateConditioningUi();
                updateRightContextUi();
                recomputeDirtyState();
            });

    connect(ui_->liveConvertHotkey, &QKeySequenceEdit::keySequenceChanged, this,
            [this](const QKeySequence&) { recomputeDirtyState(); });
    connect(ui_->deleteLearningHotkey, &QKeySequenceEdit::keySequenceChanged,
            this, [this](const QKeySequence&) { recomputeDirtyState(); });
    connect(ui_->acceptPredictionHotkey,
            &QKeySequenceEdit::keySequenceChanged, this,
            [this](const QKeySequence&) { recomputeDirtyState(); });
    connect(ui_->unpinCandidateHotkey,
            &QKeySequenceEdit::keySequenceChanged, this,
            [this](const QKeySequence&) { recomputeDirtyState(); });
    connect(ui_->zenzaiToggleHotkey, &QKeySequenceEdit::keySequenceChanged,
            this, [this](const QKeySequence&) { recomputeDirtyState(); });
    connect(ui_->kanaCycleHotkey, &QKeySequenceEdit::keySequenceChanged, this,
            [this](const QKeySequence&) { recomputeDirtyState(); });
    connect(ui_->fullwidthDirectHotkey, &QKeySequenceEdit::keySequenceChanged, this,
            [this](const QKeySequence&) { recomputeDirtyState(); });
    connect(ui_->undoCommitHotkey, &QKeySequenceEdit::keySequenceChanged, this,
            [this](const QKeySequence&) { recomputeDirtyState(); });
}

void MainWindow::onButtonClicked(QAbstractButton* button) {
    QDialogButtonBox::StandardButton standardButton = ui_->dialogButtonBox->standardButton(button);

    switch (standardButton) {
        case QDialogButtonBox::Ok:
            // 保存の完了を待つ間 (待機ダイアログの表示前を含む) にUIが編集された場合は、閉じずにその編集を残す
            // saveCurrentConfig()は待機前の状態を基準値にするため、待機中の編集は未保存の変更として[Apply]に残る
            if (saveCurrentConfig() && uiStateKey() == baselineKey_) {
                close();
            }
            break;
        case QDialogButtonBox::Apply:
            saveCurrentConfig();
            break;
        case QDialogButtonBox::Cancel:
            close();
            break;
        default:
            break;
    }
}

void MainWindow::onUseHistoryToggled(bool enabled) {
    ui_->stopStoreNewHistory->setEnabled(enabled);
    recomputeDirtyState();
}

void MainWindow::onKeypadPassthroughToggled(bool passthrough) {
    ui_->keypadWidth->setEnabled(!passthrough);
    ui_->keypadWidthLabel->setEnabled(!passthrough);
    recomputeDirtyState();
}

void MainWindow::onUseZenzaiCustomWeightToggled(bool enabled) {
    const bool customWeightEnabled =
        enabled && ui_->useZenzaiCustomWeight->isEnabled();
    ui_->zenzaiWeightPath->setEnabled(customWeightEnabled);
    ui_->browseZenzaiWeightPath->setEnabled(customWeightEnabled);
    updateConditioningUi();
    updateRightContextUi();
    recomputeDirtyState();
}

void MainWindow::onBrowseZenzaiWeightPath() {
    const QString path = QFileDialog::getOpenFileName(
        this, tr("Select custom weight"), ui_->zenzaiWeightPath->text(),
        tr("GGUF files (*.gguf)"));
    if (!path.isEmpty()) {
        ui_->zenzaiWeightPath->setText(path);
    }
}

void MainWindow::onUseUserDictToggled(bool enabled) {
    ui_->userDictTable->setEnabled(enabled);
    ui_->userDictImport->setEnabled(enabled);
    ui_->userDictExport->setEnabled(enabled);
    ui_->userDictNewEntry->setEnabled(enabled);
    onUserDictSelectionChanged();
    recomputeDirtyState();
}

void MainWindow::updateZenzaiAvailabilityUi() {
    // AIタブ上の既存の警告ウィジェットを全て除去する
    // (GPUフォールバック通知とモデル更新通知など複数のバナーが積み重なるため)
    while (ui_->aiTabScrollContentsLayout->count() > 1) {
        QLayoutItem* item = ui_->aiTabScrollContentsLayout->itemAt(1);
        QWidget* widget = item ? item->widget() : nullptr;
        if (!widget || widget->objectName() != kWarningBannerObjectName) {
            break;
        }
        ui_->aiTabScrollContentsLayout->removeWidget(widget);
        widget->deleteLater();
    }

    if (currentConfig_.available_zenzai_backend_devices_size() <= 0) {
        ui_->enableZenzai->setEnabled(false);
        ui_->zenzaiContextualConversion->setEnabled(false);
        ui_->zenzaiRightContext->setEnabled(false);
        ui_->zenzaiRightContextLabel->setEnabled(false);
        ui_->zenzaiAlignmentSeparator->setEnabled(false);
        ui_->zenzaiAlignmentSeparatorLabel->setEnabled(false);
        ui_->zenzaiCpuTiledMatmul->setEnabled(false);
        ui_->zenzaiCpuTiledMatmulLabel->setEnabled(false);
        ui_->zenzaiInferenceLimit->setEnabled(false);
        ui_->zenzaiUserPlofile->setEnabled(false);
        ui_->zenzaiTopic->setEnabled(false);
        ui_->zenzaiStyle->setEnabled(false);
        ui_->zenzaiPreference->setEnabled(false);
        ui_->zenzaiUserProfileLabel->setEnabled(false);
        ui_->zenzaiTopicLabel->setEnabled(false);
        ui_->zenzaiStyleLabel->setEnabled(false);
        ui_->zenzaiPreferenceLabel->setEnabled(false);
        ui_->useZenzaiCustomWeight->setEnabled(false);
        ui_->zenzaiWeightPath->setEnabled(false);
        ui_->browseZenzaiWeightPath->setEnabled(false);
        ui_->zenzaiBackendDevice->setEnabled(false);
        ui_->zenzaiToggleHotkey->setEnabled(false);
        ui_->nagamochiCorrectionHistory->setVisible(false);
        ui_->nagamochiCorrectionHistoryLabel->setVisible(false);
        ui_->nagamochiUserDictionaryHistory->setVisible(false);
        ui_->nagamochiUserDictionaryHistoryLabel->setVisible(false);
        ui_->manageZenzaiModels->setEnabled(false);
        ui_->manageZenzaiModels->setVisible(false);

        QWidget* warningWidget = createWarningWidget(
            tr("<b>Warning:</b> Neural conversion support not installed."), BannerKind::Warning);
        ui_->aiTabScrollContentsLayout->insertWidget(1, warningWidget);
    }
    else if (!currentConfig_.zenzai_model_available()) {
        ui_->enableZenzai->setEnabled(false);
        ui_->zenzaiContextualConversion->setEnabled(false);
        ui_->zenzaiRightContext->setEnabled(false);
        ui_->zenzaiRightContextLabel->setEnabled(false);
        ui_->zenzaiAlignmentSeparator->setEnabled(false);
        ui_->zenzaiAlignmentSeparatorLabel->setEnabled(false);
        ui_->zenzaiCpuTiledMatmul->setEnabled(false);
        ui_->zenzaiCpuTiledMatmulLabel->setEnabled(false);
        ui_->zenzaiInferenceLimit->setEnabled(false);
        ui_->zenzaiUserPlofile->setEnabled(false);
        ui_->zenzaiTopic->setEnabled(false);
        ui_->zenzaiStyle->setEnabled(false);
        ui_->zenzaiPreference->setEnabled(false);
        ui_->zenzaiUserProfileLabel->setEnabled(false);
        ui_->zenzaiTopicLabel->setEnabled(false);
        ui_->zenzaiStyleLabel->setEnabled(false);
        ui_->zenzaiPreferenceLabel->setEnabled(false);
        ui_->useZenzaiCustomWeight->setEnabled(false);
        ui_->zenzaiWeightPath->setEnabled(false);
        ui_->browseZenzaiWeightPath->setEnabled(false);
        ui_->zenzaiBackendDevice->setEnabled(false);
        ui_->zenzaiToggleHotkey->setEnabled(false);
        ui_->nagamochiCorrectionHistory->setVisible(false);
        ui_->nagamochiCorrectionHistoryLabel->setVisible(false);
        ui_->nagamochiUserDictionaryHistory->setVisible(false);
        ui_->nagamochiUserDictionaryHistoryLabel->setVisible(false);
        ui_->manageZenzaiModels->setEnabled(true);
        ui_->manageZenzaiModels->setVisible(false);

        QWidget* warningWidget = createWarningWidget(tr("<b>Warning:</b> Neural conversion model not found."),
                                                     BannerKind::Warning,
                                                     tr("Download Model"),
                                                     [this]() { onDownloadZenzaiModel(); });
        ui_->aiTabScrollContentsLayout->insertWidget(1, warningWidget);
    }
    else {
        ui_->enableZenzai->setEnabled(true);
        ui_->zenzaiContextualConversion->setEnabled(true);
        ui_->zenzaiRightContext->setEnabled(true);
        ui_->zenzaiRightContextLabel->setEnabled(true);
        ui_->zenzaiAlignmentSeparator->setEnabled(true);
        ui_->zenzaiAlignmentSeparatorLabel->setEnabled(true);
        ui_->zenzaiCpuTiledMatmul->setEnabled(true);
        ui_->zenzaiCpuTiledMatmulLabel->setEnabled(true);
        ui_->zenzaiInferenceLimit->setEnabled(true);
        ui_->zenzaiUserPlofile->setEnabled(true);
        ui_->zenzaiTopic->setEnabled(true);
        ui_->zenzaiStyle->setEnabled(true);
        ui_->zenzaiPreference->setEnabled(true);
        ui_->zenzaiUserProfileLabel->setEnabled(true);
        ui_->zenzaiTopicLabel->setEnabled(true);
        ui_->zenzaiStyleLabel->setEnabled(true);
        ui_->zenzaiPreferenceLabel->setEnabled(true);
        ui_->useZenzaiCustomWeight->setEnabled(true);
        // 上の分岐で無効化したパス欄を、onUseZenzaiCustomWeightToggled() と同じ規則で戻す
        // (モデル管理ダイアログでダウンロードした後の更新でも、チェックボックスの状態に合わせる)
        const bool customWeightEnabled = ui_->useZenzaiCustomWeight->isChecked();
        ui_->zenzaiWeightPath->setEnabled(customWeightEnabled);
        ui_->browseZenzaiWeightPath->setEnabled(customWeightEnabled);
        ui_->zenzaiBackendDevice->setEnabled(true);
        ui_->zenzaiToggleHotkey->setEnabled(true);
        ui_->manageZenzaiModels->setEnabled(true);
        ui_->manageZenzaiModels->setVisible(true);

        // 条件付け非対応モデル (Jinen系等) では条件4項目だけを追加で無効化する
        updateConditioningUi();

        // 右文脈の対応可否と文脈変換の状態を反映する
        updateRightContextUi();

        // チェックサム比較でモデルの更新要否を判定する
        // インストール済みモデルが既知の旧世代エントリ (例: zenz-v3.1) と一致した場合のみユーザに通知する
        // カスタムモデルや現行世代モデル (推奨モデルやxsmall等の正規バリアント含む) には何も表示しない
        QString modelPath = QString::fromStdString(currentConfig_.zenzai_model_path());
        // 案内表示だけの判定なので、GUIスレッドでは内容を読まない
        // 管理ディレクトリ内の旧世代モデルを、名前とサイズだけで識別する
        // 任意パスのカスタム重みは未検証のカスタム扱いで、案内を出さない
        if (!modelPath.isEmpty() && isManagedLegacyGenerationModel(modelPath, availableZenzaiModels())) {
            QWidget* warningWidget = createWarningWidget(tr("The current model is not the latest version."),
                                                         BannerKind::Info, tr("Download Update"),
                                                         [this]() { onDownloadZenzaiModel(); });
            ui_->aiTabScrollContentsLayout->insertWidget(1, warningWidget);
        }
    }

    // GPUバックエンド安全確認 (分離プローブ) の結果、
    // CPU専用にフォールバックした場合はユーザに通知する (ICDピン留めの案内を表示)
    if (currentConfig_.zenzai_gpu_probe_fallback()) {
        QWidget* warningWidget = createWarningWidget(
            tr("<b>Warning:</b> GPU acceleration was disabled because the Vulkan driver check "
               "crashed or timed out (often caused by mixed GPU vendors). "
               "Neural conversion runs on the CPU for this session. "
               "To restore GPU acceleration, set VK_DRIVER_FILES in ~/.config/hazkey-community/env "
               "to a single driver file and restart the input method."),
            BannerKind::Warning);
        ui_->aiTabScrollContentsLayout->insertWidget(1, warningWidget);
    }

    // 前回のGPU推論中に異常終了し、起動時にバックエンドデバイスをCPUへ切り替えた場合は通知する
    if (currentConfig_.zenzai_gpu_crash_fallback()) {
        QWidget* warningWidget = createWarningWidget(
            tr("<b>Warning:</b> The neural conversion server stopped unexpectedly while using the GPU, "
               "so the backend device was switched to CPU. "
               "To use the GPU again, select it in Backend and save. "
               "If it keeps crashing, keep using the CPU."),
            BannerKind::Warning);
        ui_->aiTabScrollContentsLayout->insertWidget(1, warningWidget);
    }

    updateGpuKeepaliveUi();
    updateCandidatePinHotkeysUi();
}

void MainWindow::updateConditioningUi() {
    // AIタブ全体が無効な場合は [updateZenzaiAvailabilityUi] が全項目を無効化済み
    if (!ui_->enableZenzai->isEnabled()) {
        return;
    }

    const QString customPath   = ui_->zenzaiWeightPath->text().trimmed();
    const bool useCustomWeight = ui_->useZenzaiCustomWeight->isChecked() && !customPath.isEmpty();
    bool supported = true;

    if (useCustomWeight) {
        // カタログ外のカスタム重みは、ファイル名とGGUFのアーキテクチャから判定する
        // (Nagamochiは、接尾辞の規則に当てはまらなくても条件付けに対応する)
        supported = zenzaiModelSupportsConditioning(customPath);
    }
    else {
        supported = zenzaiModelSupportsConditioning(ZenzaiModelManager::getActiveModelKey());
    }

    // ユーザープロファイルは条件付け非対応モデル (jinen系) でも常に編集できる
    // 非対応モデルではサーバ側でプロファイルを左文脈の先頭 (末尾25文字) に折り込むため、無効化する代わりにツールチップでその挙動を説明する
    ui_->zenzaiUserPlofile->setEnabled(true);
    ui_->zenzaiUserProfileLabel->setEnabled(true);
    const QString profileTip = supported
                                   ? QString()
                                   : tr("For this model, the profile is added to the beginning of the left context (last 25 characters).");
    ui_->zenzaiUserPlofile->setToolTip(profileTip);
    ui_->zenzaiUserProfileLabel->setToolTip(profileTip);

    ui_->zenzaiTopic->setEnabled(supported);
    ui_->zenzaiStyle->setEnabled(supported);
    ui_->zenzaiPreference->setEnabled(supported);
    ui_->zenzaiTopicLabel->setEnabled(supported);
    ui_->zenzaiStyleLabel->setEnabled(supported);
    ui_->zenzaiPreferenceLabel->setEnabled(supported);

    const QString reason = supported ? QString() : tr("Not supported by the active model.");

    ui_->zenzaiTopic->setToolTip(reason);
    ui_->zenzaiStyle->setToolTip(reason);
    ui_->zenzaiPreference->setToolTip(reason);
}

void MainWindow::updateRightContextUi() {
    // AIタブ全体が無効な場合は [updateZenzaiAvailabilityUi] が全項目を無効化済み
    if (!ui_->enableZenzai->isEnabled()) {
        return;
    }

    const QString customPath   = ui_->zenzaiWeightPath->text().trimmed();
    const bool useCustomWeight = ui_->useZenzaiCustomWeight->isChecked() && !customPath.isEmpty();

    // カタログ外のカスタム重みはファイル名で推定する
    const bool supported = useCustomWeight
                               ? zenzaiModelSupportsRightContext(customPath)
                               : zenzaiModelSupportsRightContext(ZenzaiModelManager::getActiveModelKey());

    // 右文脈はモデル対応かつ「文脈変換を使用」がONのときだけ有効
    // チェック状態は変更しない
    const QString notSupportedReason = tr("Not supported by the active model.");
    const bool contextualOn = ui_->zenzaiContextualConversion->isChecked();
    const bool rightContextEnabled = supported && contextualOn;
    QString rightContextTip;
    if (!supported) {
        rightContextTip = notSupportedReason;
    } else if (!contextualOn) {
        rightContextTip = tr("Requires contextual conversion.");
    } else {
        rightContextTip =
            tr("Converts considering the text to the right of the cursor as well.\n"
               "Requires a zenz-v3.2 or newer model, or Nagamochi, and only works while "
               "\"Use contextual conversion\" is enabled.");
    }
    ui_->zenzaiRightContext->setEnabled(rightContextEnabled);
    ui_->zenzaiRightContextLabel->setEnabled(rightContextEnabled);
    ui_->zenzaiRightContext->setToolTip(rightContextTip);
    ui_->zenzaiRightContextLabel->setToolTip(rightContextTip);

    // アラインメント区切りはモデルの厳格な対応判定だけで有効化する ("文脈変換を使用" には連動しない)
    // チェック状態は変更しない
    const bool separatorSupported = useCustomWeight
                                        ? zenzaiModelSupportsAlignmentSeparator(customPath)
                                        : zenzaiModelSupportsAlignmentSeparator(ZenzaiModelManager::getActiveModelKey());
    const QString separatorTip = separatorSupported
        ? tr("When only the part before the cursor is converted (for example after moving the clause boundary with Shift+Left/Right),\n"
             "tells the converter where the cursor is and what follows it.\n"
             "Requires a zenz-v3.2 or newer model, or Nagamochi.")
        : notSupportedReason;
    ui_->zenzaiAlignmentSeparator->setEnabled(separatorSupported);
    ui_->zenzaiAlignmentSeparatorLabel->setEnabled(separatorSupported);
    ui_->zenzaiAlignmentSeparator->setToolTip(separatorTip);
    ui_->zenzaiAlignmentSeparatorLabel->setToolTip(separatorTip);

    // 訂正履歴とユーザ辞書の語の履歴はNagamochiのみで働くため、他のモデルでは表示しない
    // チェック状態は変更しない
    const bool nagamochi = zenzaiModelIsNagamochi(
        useCustomWeight ? customPath : ZenzaiModelManager::getActiveModelKey());
    ui_->nagamochiCorrectionHistory->setVisible(nagamochi);
    ui_->nagamochiCorrectionHistoryLabel->setVisible(nagamochi);
    ui_->nagamochiUserDictionaryHistory->setVisible(nagamochi);
    ui_->nagamochiUserDictionaryHistoryLabel->setVisible(nagamochi);
}

void MainWindow::updateGpuKeepaliveUi() {
    // AIタブ全体の有効状態とは独立に、実行時情報から可否を決め直す
    const bool zenzaiUsable =
        currentConfig_.available_zenzai_backend_devices_size() > 0 &&
        currentConfig_.zenzai_model_available() &&
        !currentConfig_.zenzai_gpu_probe_fallback();

    // 選択中のデバイスが最新の一覧にあるVulkanのGPUの時だけスリープ防止を有効にする
    const QString deviceName = ui_->zenzaiBackendDevice->currentData().toString();
    bool vulkanDeviceSelected = false;
    for (int i = 0; i < currentConfig_.available_zenzai_backend_devices_size();
         ++i) {
        const QString candidate = QString::fromStdString(
            currentConfig_.available_zenzai_backend_devices(i).name());
        if (candidate == deviceName && candidate.startsWith("Vulkan")) {
            vulkanDeviceSelected = true;
            break;
        }
    }

    const bool keepaliveUsable = zenzaiUsable && vulkanDeviceSelected;
    const bool secondsUsable = keepaliveUsable && ui_->zenzaiGpuKeepalive->isChecked();

    ui_->zenzaiGpuKeepalive->setEnabled(keepaliveUsable);
    ui_->zenzaiGpuKeepaliveLabel->setEnabled(keepaliveUsable);
    ui_->zenzaiGpuKeepaliveSeconds->setEnabled(secondsUsable);
    ui_->zenzaiGpuKeepaliveSecondsLabel->setEnabled(secondsUsable);
}

void MainWindow::updateCandidatePinHotkeysUi() {
    // 候補の固定・解除はニューラル変換が有効な時のみ働く
    // 無効表示でもキーの値は保持し、保存や未保存変更の判定には影響させない
    const bool available = ui_->enableZenzai->isEnabled() && ui_->enableZenzai->isChecked();
    ui_->acceptPredictionHotkey->setEnabled(available);
    ui_->acceptPredictionHotkeyLabel->setEnabled(available);
    ui_->unpinCandidateHotkey->setEnabled(available);
    ui_->unpinCandidateHotkeyLabel->setEnabled(available);
    const QString pinTip = available
                               ? tr("Pins the selected candidate, or the displayed conversion result if none is selected.\n"
                                    "Press again after typing more to extend the pinned range.\n"
                                    "Only works while neural conversion is enabled.")
                               : tr("Unavailable because neural conversion is disabled.");
    const QString unpinTip = available
                                 ? tr("Unpins the most recently pinned part, one step at a time.\n"
                                      "Clear the field to disable it.\n"
                                      "Only works while neural conversion is enabled.")
                                 : tr("Unavailable because neural conversion is disabled.");
    ui_->acceptPredictionHotkey->setToolTip(pinTip);
    ui_->acceptPredictionHotkeyLabel->setToolTip(pinTip);
    ui_->unpinCandidateHotkey->setToolTip(unpinTip);
    ui_->unpinCandidateHotkeyLabel->setToolTip(unpinTip);
}

bool MainWindow::loadCurrentConfig(bool fetchConfig) {
    if (fetchConfig) {
        // 取得は作業スレッドで行い、サーバが応答しない間も画面の再描画を止めない
        const auto call = runServerCallAsync(this, tr("Loading configuration..."),
                                             [this]() { return server_.getConfig(); });
        if (!call.completed() || !call.value->has_value()) {
            return false;
        }

        currentConfig_ = call.value->value();
        if (currentConfig_.profiles_size() == 0) {
            return false;
        }

        currentProfile_ = currentConfig_.mutable_profiles(0);
        if (!currentProfile_) {
            return false;
        }
    }

    // 設定からUIへの流し込みはプログラムの動作であり、シグナルハンドラがユーザの未保存編集として報告してはならない
    setConfigLoading(true);

    updateZenzaiAvailabilityUi();

    // Zenzaiバックエンドデバイスを読み込む
    ui_->zenzaiBackendDevice->clear();
    for (int i = 0; i < currentConfig_.available_zenzai_backend_devices_size();
         ++i) {
        const auto& device = currentConfig_.available_zenzai_backend_devices(i);
        QString deviceName = QString::fromStdString(device.name());
        QString deviceDesc = QString::fromStdString(device.desc());
        QString displayText = deviceName;
        if (!deviceDesc.isEmpty()) {
            displayText += " : " + deviceDesc;
        }
        ui_->zenzaiBackendDevice->addItem(displayText, deviceName);
    }

    // 現在のデバイス選択を設定する
    QString currentDevice =
        QString::fromStdString(currentProfile_->zenzai_backend_device_name());
    if (!currentDevice.isEmpty()) {
        int index = ui_->zenzaiBackendDevice->findData(currentDevice);
        if (index >= 0) {
            ui_->zenzaiBackendDevice->setCurrentIndex(index);
        }
    }

    SET_COMBO_FROM_CONFIG(ConfigDefs::AutoConvertMode, ui_->autoConvertion, currentProfile_->auto_convert_mode());
    SET_COMBO_FROM_CONFIG(ConfigDefs::AuxTextMode, ui_->auxiliaryText, currentProfile_->aux_text_mode());
    SET_COMBO_FROM_CONFIG(ConfigDefs::SuggestionListMode, ui_->suggestionList, currentProfile_->suggestion_list_mode());
    SET_COMBO_FROM_CONFIG(ConfigDefs::CandidateDigitKeyAction, ui_->candidateDigitKeyAction, currentProfile_->candidate_digit_key_action());
    // フィールドが無い場合は既定のONとする
    SET_CHECKBOX(ui_->kanaDigitRowInput,
                 currentProfile_->has_kana_digit_row_input()
                     ? currentProfile_->kana_digit_row_input()
                     : ConfigDefs::CheckboxDefaults::KANA_DIGIT_ROW_INPUT,
                 ConfigDefs::CheckboxDefaults::KANA_DIGIT_ROW_INPUT);
    // フィールドが無い場合はUNSPECIFIEDとなり、素通りとして表示する
    ConfigDefs::KeypadInputMode::setToUi(ui_->keypadPassthrough,
                                         ui_->keypadWidth,
                                         currentProfile_->keypad_input_mode());
    // チェック状態が変わらない場合はtoggledが発火しないため、有効状態を明示的に揃える
    ui_->keypadWidth->setEnabled(!ui_->keypadPassthrough->isChecked());
    ui_->keypadWidthLabel->setEnabled(!ui_->keypadPassthrough->isChecked());

    SET_SPINBOX(ui_->numSuggestion, currentProfile_->num_suggestions(), ConfigDefs::SpinboxDefaults::NUM_SUGGESTIONS);
    const int autoConvertMinChars = currentProfile_->auto_convert_min_chars();
    SET_SPINBOX(ui_->autoConvertMinChars,
                autoConvertMinChars > 0
                    ? autoConvertMinChars
                    : ConfigDefs::SpinboxDefaults::AUTO_CONVERT_MIN_CHARS,
                ConfigDefs::SpinboxDefaults::AUTO_CONVERT_MIN_CHARS);
    SET_SPINBOX(ui_->numCandidatesPerPage,
                currentProfile_->num_candidates_per_page(),
                ConfigDefs::SpinboxDefaults::NUM_CANDIDATES_PER_PAGE);
    SET_SPINBOX(ui_->zenzaiInferenceLimit,
                currentProfile_->zenzai_infer_limit(),
                ConfigDefs::SpinboxDefaults::ZENZAI_INFERENCE_LIMIT);
    // 未設定と範囲外は既定値へ戻す (上限超過はQSpinBoxが丸める)
    const int gpuKeepaliveSeconds =
        currentProfile_->has_zenzai_gpu_keepalive_seconds() &&
                currentProfile_->zenzai_gpu_keepalive_seconds() > 0
            ? currentProfile_->zenzai_gpu_keepalive_seconds()
            : ConfigDefs::SpinboxDefaults::ZENZAI_GPU_KEEPALIVE_SECONDS;
    SET_SPINBOX(ui_->zenzaiGpuKeepaliveSeconds, gpuKeepaliveSeconds,
                ConfigDefs::SpinboxDefaults::ZENZAI_GPU_KEEPALIVE_SECONDS);

    SET_CHECKBOX(ui_->useHistory, currentProfile_->use_input_history(),
                 ConfigDefs::CheckboxDefaults::USE_HISTORY);
    SET_CHECKBOX(ui_->stopStoreNewHistory,
                 currentProfile_->stop_store_new_history(),
                 ConfigDefs::CheckboxDefaults::STOP_STORE_NEW_HISTORY);
    SET_CHECKBOX(ui_->useProfileIndependentHistory,
                 currentProfile_->use_profile_independent_history(),
                 ConfigDefs::CheckboxDefaults::USE_PROFILE_INDEPENDENT_HISTORY);
    SET_CHECKBOX(ui_->useRichSuggestion, currentProfile_->use_rich_suggestion(),
                 ConfigDefs::CheckboxDefaults::USE_RICH_SUGGESTION);
    SET_CHECKBOX(ui_->useRichCandidates, currentProfile_->use_rich_candidates(),
                 ConfigDefs::CheckboxDefaults::USE_RICH_CANDIDATES);
    SET_CHECKBOX(ui_->enableZenzai, currentProfile_->zenzai_enable(),
                 ConfigDefs::CheckboxDefaults::ENABLE_ZENZAI);
    SET_CHECKBOX(ui_->zenzaiContextualConversion,
                 currentProfile_->zenzai_contextual_mode(),
                 ConfigDefs::CheckboxDefaults::ZENZAI_CONTEXTUAL);
    SET_CHECKBOX(ui_->zenzaiRightContext,
                 currentProfile_->zenzai_right_context(),
                 ConfigDefs::CheckboxDefaults::ZENZAI_RIGHT_CONTEXT);
    SET_CHECKBOX(ui_->zenzaiAlignmentSeparator,
                 currentProfile_->zenzai_alignment_separator(),
                 ConfigDefs::CheckboxDefaults::ZENZAI_ALIGNMENT_SEPARATOR);
    SET_CHECKBOX(ui_->zenzaiCpuTiledMatmul,
                 currentProfile_->zenzai_cpu_tiled_matmul(),
                 ConfigDefs::CheckboxDefaults::ZENZAI_CPU_TILED_MATMUL);
    SET_CHECKBOX(ui_->zenzaiGpuKeepalive,
                 currentProfile_->zenzai_gpu_keepalive(),
                 ConfigDefs::CheckboxDefaults::ZENZAI_GPU_KEEPALIVE);
    // Nagamochiの2項目は、フィールドが無い場合は既定のONとする
    SET_CHECKBOX(ui_->nagamochiCorrectionHistory,
                 currentProfile_->has_nagamochi_correction_history()
                     ? currentProfile_->nagamochi_correction_history()
                     : ConfigDefs::CheckboxDefaults::NAGAMOCHI_CORRECTION_HISTORY,
                 ConfigDefs::CheckboxDefaults::NAGAMOCHI_CORRECTION_HISTORY);
    SET_CHECKBOX(ui_->nagamochiUserDictionaryHistory,
                 currentProfile_->has_nagamochi_user_dictionary_history()
                     ? currentProfile_->nagamochi_user_dictionary_history()
                     : ConfigDefs::CheckboxDefaults::NAGAMOCHI_USER_DICTIONARY_HISTORY,
                 ConfigDefs::CheckboxDefaults::NAGAMOCHI_USER_DICTIONARY_HISTORY);
    SET_CHECKBOX(ui_->useZenzaiCustomWeight,
                 currentProfile_->use_zenzai_custom_weight(),
                 ConfigDefs::CheckboxDefaults::USE_ZENZAI_CUSTOM_WEIGHT);

    const bool useUserDict = currentProfile_->has_use_user_dictionary()
                                 ? currentProfile_->use_user_dictionary()
                                 : true;
    SET_CHECKBOX(ui_->useUserDict, useUserDict, true);
    onUseUserDictToggled(useUserDict);

    auto specialConversions = &currentProfile_->special_conversion_mode();
    SET_CHECKBOX(ui_->halfwidthKatakanaConversion,
                 specialConversions->halfwidth_katakana(),
                 ConfigDefs::CheckboxDefaults::HALFWIDTH_KATAKANA);
    const bool extendedEmoji = specialConversions->has_extended_emoji()
                                   ? specialConversions->extended_emoji()
                                   : ConfigDefs::CheckboxDefaults::EXTENDED_EMOJI;
    SET_CHECKBOX(ui_->extendedEmojiConversion, extendedEmoji,
                 ConfigDefs::CheckboxDefaults::EXTENDED_EMOJI);
    const bool symbolConversion = specialConversions->has_symbol()
                                      ? specialConversions->symbol()
                                      : ConfigDefs::CheckboxDefaults::SYMBOL;
    SET_CHECKBOX(ui_->symbolConversion, symbolConversion,
                 ConfigDefs::CheckboxDefaults::SYMBOL);
    SET_CHECKBOX(ui_->commaSeparatedNumCoversion,
                 specialConversions->comma_separated_number(),
                 ConfigDefs::CheckboxDefaults::COMMA_SEPARATED_NUMBER);
    SET_CHECKBOX(ui_->calendarConversion, specialConversions->calendar(),
                 ConfigDefs::CheckboxDefaults::CALENDER);
    SET_CHECKBOX(ui_->timeConversion, specialConversions->time(),
                 ConfigDefs::CheckboxDefaults::TIME);
    SET_CHECKBOX(ui_->mailDomainConversion, specialConversions->mail_domain(),
                 ConfigDefs::CheckboxDefaults::MAIL_DOMAIN);
    SET_CHECKBOX(ui_->unicodeCodePointConversion,
                 specialConversions->unicode_codepoint(),
                 ConfigDefs::CheckboxDefaults::UNICODE_CODEPOINT);
    SET_CHECKBOX(ui_->romanTypographyConversion,
                 specialConversions->roman_typography(),
                 ConfigDefs::CheckboxDefaults::ROMAN_TYPOGRAPHY);
    SET_CHECKBOX(ui_->hazkeyVersionConversion,
                 specialConversions->hazkey_version(),
                 ConfigDefs::CheckboxDefaults::HAZKEY_VERSION);
    SET_CHECKBOX(ui_->relativeDateConversion,
                 specialConversions->relative_date(),
                 ConfigDefs::CheckboxDefaults::RELATIVE_DATE);

    const bool useAddressDict = currentProfile_->has_use_address_dictionary()
                                    ? currentProfile_->use_address_dictionary()
                                    : ConfigDefs::CheckboxDefaults::ADDRESS_DICTIONARY;
    SET_CHECKBOX(ui_->useAddressDict, useAddressDict,
                 ConfigDefs::CheckboxDefaults::ADDRESS_DICTIONARY);

    const bool useEngineeringDict =
        currentProfile_->has_use_engineering_dictionary()
            ? currentProfile_->use_engineering_dictionary()
            : ConfigDefs::CheckboxDefaults::ENGINEERING_DICTIONARY;
    SET_CHECKBOX(ui_->useEngineeringDict, useEngineeringDict,
                 ConfigDefs::CheckboxDefaults::ENGINEERING_DICTIONARY);

    const bool usePostalCodeConversion =
        currentProfile_->has_use_postal_code_conversion()
            ? currentProfile_->use_postal_code_conversion()
            : ConfigDefs::CheckboxDefaults::POSTAL_CODE_CONVERSION;
    SET_CHECKBOX(ui_->usePostalCodeConversion, usePostalCodeConversion,
                 ConfigDefs::CheckboxDefaults::POSTAL_CODE_CONVERSION);

    // 誤字の訂正候補 (既定OFF) も[全て選択]/[全て解除]の対象に含まれる
    // (onCheckAllConversion() / onUncheckAllConversion() を参照)
    const bool useTypoCorrection =
        currentProfile_->has_use_typo_correction()
            ? currentProfile_->use_typo_correction()
            : ConfigDefs::CheckboxDefaults::TYPO_CORRECTION;
    SET_CHECKBOX(ui_->useTypoCorrection, useTypoCorrection,
                 ConfigDefs::CheckboxDefaults::TYPO_CORRECTION);

    ui_->stopStoreNewHistory->setEnabled(currentProfile_->use_input_history());
    onUseZenzaiCustomWeightToggled(ui_->useZenzaiCustomWeight->isChecked());

    SET_LINEEDIT(ui_->submodeEntryPointChars,
                 currentProfile_->submode_entry_point_chars(),
                 "ABCDEFGHIJKLMNOPQRSTUVWXYZ");
    SET_LINEEDIT(ui_->zenzaiUserPlofile, currentProfile_->zenzai_profile(), "");
    SET_LINEEDIT(ui_->zenzaiTopic, currentProfile_->zenzai_topic(), "");
    SET_LINEEDIT(ui_->zenzaiStyle, currentProfile_->zenzai_style(), "");
    SET_LINEEDIT(ui_->zenzaiPreference, currentProfile_->zenzai_preference(), "");
    SET_LINEEDIT(ui_->zenzaiWeightPath, currentProfile_->zenzai_weight_path(), "");

    {
        const std::string storedHotkey = currentProfile_->auto_convert_hotkey();
        const QString fcitxStr = QString::fromStdString(
            storedHotkey.empty() ? "Control+Shift+L" : storedHotkey);
        ui_->liveConvertHotkey->setKeySequence(
            qKeySequenceFromFcitxKeyString(fcitxStr));
    }

    {
        // 学習データ削除ホットキー
        // 空の場合はクライアント内蔵の既定値を使用する
        const std::string storedDeleteHotkey = currentProfile_->delete_learning_hotkey();
        const QString fcitxStr = QString::fromStdString(
        storedDeleteHotkey.empty() ? "Control+D" : storedDeleteHotkey);
        ui_->deleteLearningHotkey->setKeySequence(qKeySequenceFromFcitxKeyString(fcitxStr));
    }

    {
        // 候補の固定ホットキー
        // 空の場合はクライアント内蔵の既定値を使用する
        const std::string storedAcceptHotkey = currentProfile_->accept_prediction_hotkey();
        const QString fcitxAcceptStr = QString::fromStdString(storedAcceptHotkey.empty() ? "F5" : storedAcceptHotkey);
        ui_->acceptPredictionHotkey->setKeySequence(qKeySequenceFromFcitxKeyString(fcitxAcceptStr));
    }

    {
        // 候補の固定の解除ホットキー
        // 他のホットキーと異なり、空文字列は無効を表すため既定値で置き換えない
        // フィールドが無い場合 (旧サーバ) だけ、クライアントと同じ既定値を表示する
        const QString fcitxUnpinStr =
            currentProfile_->has_unpin_candidate_hotkey()
                ? QString::fromStdString(currentProfile_->unpin_candidate_hotkey())
                : QStringLiteral("Shift+F5");
        ui_->unpinCandidateHotkey->setKeySequence(
            qKeySequenceFromFcitxKeyString(fcitxUnpinStr));
    }

    {
        // ニューラル変換切替ホットキー
        // 空の場合はクライアント内蔵の既定値を使用する
        const std::string storedZenzaiToggleHotkey = currentProfile_->zenzai_toggle_hotkey();
        const QString fcitxZenzaiToggleStr = QString::fromStdString(storedZenzaiToggleHotkey.empty() ? "Control+Alt+Z"
                                                                                                     : storedZenzaiToggleHotkey);
        ui_->zenzaiToggleHotkey->setKeySequence(qKeySequenceFromFcitxKeyString(fcitxZenzaiToggleStr));
    }

    {
        // カナ種切替ホットキー
        // 他のホットキーと異なり、空文字列は無効を表すため既定値で置き換えない
        // フィールドが無い場合 (旧サーバ) だけ、クライアントと同じ既定値を表示する
        const QString fcitxKanaCycleStr =
            currentProfile_->has_kana_cycle_hotkey()
                ? QString::fromStdString(currentProfile_->kana_cycle_hotkey())
                : QStringLiteral("Muhenkan");
        ui_->kanaCycleHotkey->setKeySequence(qKeySequenceFromFcitxKeyString(fcitxKanaCycleStr));
    }

    {
        // 全角の直接入力ホットキー
        // 空文字列は無効を表すため既定値で置き換えない
        // フィールドが無い場合 (旧サーバ) も、クライアントと同じく無効として表示する
        ui_->fullwidthDirectHotkey->setKeySequence(qKeySequenceFromFcitxKeyString(
            QString::fromStdString(currentProfile_->fullwidth_direct_hotkey())));
    }

    // 確定取消ホットキー
    // 他のホットキーと異なり、空文字列は無効を表すため既定値で置き換えない
    // フィールドが無い場合 (旧サーバ) だけ、クライアントと同じ既定値を表示する
    {
        const QString fcitxUndoCommitStr =
            currentProfile_->has_undo_commit_hotkey()
                ? QString::fromStdString(currentProfile_->undo_commit_hotkey())
                : QStringLiteral("Control+Alt+U");
        ui_->undoCommitHotkey->setKeySequence(
            qKeySequenceFromFcitxKeyString(fcitxUndoCommitStr));
    }

    // 入力テーブル設定を読み込む
    loadInputTables();

    // キーマップ設定を読み込む
    loadKeymaps();

    // 注記ラベル内のXDG_CONFIG_HOMEを更新する
    QString xdgConfigHome = QString::fromStdString(currentConfig_.xdg_config_home_path());
    if (!xdgConfigHome.isEmpty()) {
        // 末尾のスラッシュを除去して二重スラッシュを避ける
        if (xdgConfigHome.endsWith('/')) {
            xdgConfigHome.chop(1);
        }

        QString keymapNoteText = ui_->keymapAdvancedNote->text();
        keymapNoteText.replace("$XDG_CONFIG_HOME/hazkey-community", xdgConfigHome);
        ui_->keymapAdvancedNote->setText(keymapNoteText);

        QString inputTableNoteText = ui_->inputTableAdvancedNote->text();
        inputTableNoteText.replace("$XDG_CONFIG_HOME/hazkey-community", xdgConfigHome);
        ui_->inputTableAdvancedNote->setText(inputTableNoteText);
    }

    // Advancedタブの設定をBasicタブへ同期する
    syncAdvancedToBasic();

    updateGpuKeepaliveUi();
    updateCandidatePinHotkeysUi();

    setConfigLoading(false);

    // サーバからの新規取得で保存済み基準値を確立する
    // Resetプレビュー (fetchConfig == false) では更新しないため、保存済み設定と異なる既定プレビューでもApplyが有効のままになる
    if (fetchConfig) {
        updateBaseline();
    }

    recomputeDirtyState();

    return true;
}

bool MainWindow::saveCurrentConfig() {
    if (!currentProfile_) {
        QMessageBox::warning(this, tr("Error"), tr("No configuration profile loaded."));
        return false;
    }

    currentProfile_->set_auto_convert_mode(
        GET_COMBO_TO_CONFIG(ConfigDefs::AutoConvertMode, ui_->autoConvertion));
    currentProfile_->set_aux_text_mode(
        GET_COMBO_TO_CONFIG(ConfigDefs::AuxTextMode, ui_->auxiliaryText));
    currentProfile_->set_suggestion_list_mode(GET_COMBO_TO_CONFIG(
        ConfigDefs::SuggestionListMode, ui_->suggestionList));
    currentProfile_->set_candidate_digit_key_action(GET_COMBO_TO_CONFIG(
        ConfigDefs::CandidateDigitKeyAction, ui_->candidateDigitKeyAction));
    currentProfile_->set_kana_digit_row_input(
        GET_CHECKBOX_BOOL(ui_->kanaDigitRowInput));
    currentProfile_->set_keypad_input_mode(ConfigDefs::KeypadInputMode::getFromUi(
        ui_->keypadPassthrough, ui_->keypadWidth));

    currentProfile_->set_num_suggestions(GET_SPINBOX_INT(ui_->numSuggestion));
    currentProfile_->set_auto_convert_min_chars(
        GET_SPINBOX_INT(ui_->autoConvertMinChars));
    currentProfile_->set_num_candidates_per_page(
        GET_SPINBOX_INT(ui_->numCandidatesPerPage));
    currentProfile_->set_zenzai_infer_limit(
        GET_SPINBOX_INT(ui_->zenzaiInferenceLimit));
    currentProfile_->set_zenzai_gpu_keepalive_seconds(
        GET_SPINBOX_INT(ui_->zenzaiGpuKeepaliveSeconds));

    currentProfile_->set_use_input_history(GET_CHECKBOX_BOOL(ui_->useHistory));
    currentProfile_->set_stop_store_new_history(
        GET_CHECKBOX_BOOL(ui_->stopStoreNewHistory));
    currentProfile_->set_use_profile_independent_history(
        GET_CHECKBOX_BOOL(ui_->useProfileIndependentHistory));
    currentProfile_->set_use_rich_suggestion(
        GET_CHECKBOX_BOOL(ui_->useRichSuggestion));
    currentProfile_->set_use_rich_candidates(
        GET_CHECKBOX_BOOL(ui_->useRichCandidates));
    currentProfile_->set_zenzai_enable(GET_CHECKBOX_BOOL(ui_->enableZenzai));
    currentProfile_->set_zenzai_contextual_mode(
        GET_CHECKBOX_BOOL(ui_->zenzaiContextualConversion));
    currentProfile_->set_zenzai_right_context(
        GET_CHECKBOX_BOOL(ui_->zenzaiRightContext));
    currentProfile_->set_zenzai_alignment_separator(
        GET_CHECKBOX_BOOL(ui_->zenzaiAlignmentSeparator));
    currentProfile_->set_zenzai_cpu_tiled_matmul(
        GET_CHECKBOX_BOOL(ui_->zenzaiCpuTiledMatmul));
    currentProfile_->set_zenzai_gpu_keepalive(
        GET_CHECKBOX_BOOL(ui_->zenzaiGpuKeepalive));
    currentProfile_->set_nagamochi_correction_history(
        GET_CHECKBOX_BOOL(ui_->nagamochiCorrectionHistory));
    currentProfile_->set_nagamochi_user_dictionary_history(
        GET_CHECKBOX_BOOL(ui_->nagamochiUserDictionaryHistory));
    currentProfile_->set_use_zenzai_custom_weight(
        GET_CHECKBOX_BOOL(ui_->useZenzaiCustomWeight));
    currentProfile_->set_use_user_dictionary(GET_CHECKBOX_BOOL(ui_->useUserDict));

    auto* specialConversions =
        currentProfile_->mutable_special_conversion_mode();
    specialConversions->set_halfwidth_katakana(
        GET_CHECKBOX_BOOL(ui_->halfwidthKatakanaConversion));
    specialConversions->set_extended_emoji(
        GET_CHECKBOX_BOOL(ui_->extendedEmojiConversion));
    specialConversions->set_symbol(GET_CHECKBOX_BOOL(ui_->symbolConversion));
    specialConversions->set_comma_separated_number(
        GET_CHECKBOX_BOOL(ui_->commaSeparatedNumCoversion));
    specialConversions->set_calendar(
        GET_CHECKBOX_BOOL(ui_->calendarConversion));
    specialConversions->set_time(GET_CHECKBOX_BOOL(ui_->timeConversion));
    specialConversions->set_mail_domain(
        GET_CHECKBOX_BOOL(ui_->mailDomainConversion));
    specialConversions->set_unicode_codepoint(
        GET_CHECKBOX_BOOL(ui_->unicodeCodePointConversion));
    specialConversions->set_roman_typography(
        GET_CHECKBOX_BOOL(ui_->romanTypographyConversion));
    specialConversions->set_hazkey_version(
        GET_CHECKBOX_BOOL(ui_->hazkeyVersionConversion));
    specialConversions->set_relative_date(
        GET_CHECKBOX_BOOL(ui_->relativeDateConversion));
    currentProfile_->set_use_address_dictionary(
        GET_CHECKBOX_BOOL(ui_->useAddressDict));
    currentProfile_->set_use_engineering_dictionary(
        GET_CHECKBOX_BOOL(ui_->useEngineeringDict));
    currentProfile_->set_use_postal_code_conversion(
        GET_CHECKBOX_BOOL(ui_->usePostalCodeConversion));
    currentProfile_->set_use_typo_correction(
        GET_CHECKBOX_BOOL(ui_->useTypoCorrection));

    currentProfile_->set_submode_entry_point_chars(
        GET_LINEEDIT_STRING(ui_->submodeEntryPointChars));
    currentProfile_->set_zenzai_profile(
        GET_LINEEDIT_STRING(ui_->zenzaiUserPlofile));
    currentProfile_->set_zenzai_topic(GET_LINEEDIT_STRING(ui_->zenzaiTopic));
    currentProfile_->set_zenzai_style(GET_LINEEDIT_STRING(ui_->zenzaiStyle));
    currentProfile_->set_zenzai_preference(
        GET_LINEEDIT_STRING(ui_->zenzaiPreference));
    currentProfile_->set_zenzai_weight_path(
        GET_LINEEDIT_STRING(ui_->zenzaiWeightPath));
    currentProfile_->set_auto_convert_hotkey(
        fcitxKeyStringFromQKeySequence(ui_->liveConvertHotkey->keySequence())
            .toStdString());
    currentProfile_->set_delete_learning_hotkey(
        fcitxKeyStringFromQKeySequence(
            ui_->deleteLearningHotkey->keySequence())
            .toStdString());
    currentProfile_->set_accept_prediction_hotkey(
        fcitxKeyStringFromQKeySequence(
            ui_->acceptPredictionHotkey->keySequence())
            .toStdString());
    currentProfile_->set_unpin_candidate_hotkey(
        fcitxKeyStringFromQKeySequence(
            ui_->unpinCandidateHotkey->keySequence())
            .toStdString());
    currentProfile_->set_zenzai_toggle_hotkey(
        fcitxKeyStringFromQKeySequence(ui_->zenzaiToggleHotkey->keySequence())
            .toStdString());
    currentProfile_->set_kana_cycle_hotkey(
        fcitxKeyStringFromQKeySequence(ui_->kanaCycleHotkey->keySequence())
            .toStdString());
    currentProfile_->set_fullwidth_direct_hotkey(
        fcitxKeyStringFromQKeySequence(
            ui_->fullwidthDirectHotkey->keySequence())
            .toStdString());
    currentProfile_->set_undo_commit_hotkey(
        fcitxKeyStringFromQKeySequence(ui_->undoCommitHotkey->keySequence())
            .toStdString());

    // AIモデルバックエンドデバイスを保存する
    QString selectedDevice = ui_->zenzaiBackendDevice->currentData().toString();
    currentProfile_->set_zenzai_backend_device_name(selectedDevice.toStdString());

    // 入力テーブル設定を保存する
    saveInputTables();

    // キーマップ設定を保存する
    saveKeymaps();

    // サーバへ保存する
    try {
        // 送信内容と基準値は待機前の状態で確定する
        // 待機中にUIが編集されても、その編集を保存済みとして扱わないため
        const QString savedKey = uiStateKey();
        // 送信したデバイス名を待機前に確定し、警告の解除判定に使う
        const std::string savedDevice = currentProfile_->zenzai_backend_device_name();
        const auto call = runServerCallAsync(
            this, tr("Saving configuration..."),
            [this, config = currentConfig_]() {
                server_.setCurrentConfig(config);
                return true;
            });
        if (!call.completed()) {
            // Busy: 他のサーバ呼び出しの実行中 / Aborted: アプリケーション終了中
            // いずれも保存していないため、基準値は変更しない
            return false;
        }
        // 成功した保存でのみ基準値を更新する
        // 失敗時は基準値と[Apply]ボタンをそのままにしてユーザが再試行できるようにする
        baselineKey_ = savedKey;
        recomputeDirtyState();
        // GPUを選び直して保存するとサーバは切替の通知を解除するため、[Apply]で画面を開いたままでも警告を消す
        if (currentConfig_.zenzai_gpu_crash_fallback() && !savedDevice.empty() && savedDevice != "CPU") {
            currentConfig_.set_zenzai_gpu_crash_fallback(false);
            updateZenzaiAvailabilityUi();
        }
        return true;
    }
    catch (const std::exception& e) {
        QMessageBox::critical(this, tr("Save Error"), tr("Failed to save configuration: %1").arg(e.what()));
        return false;
    }
    catch (...) {
        QMessageBox::critical(this, tr("Save Error"), tr("An unknown error occurred while saving configuration."));
        return false;
    }
}

void MainWindow::setupInputTableLists() {
    // ダブルクリックで一覧間を移動できるようにする
    connect(ui_->enabledTableList, &QListWidget::itemDoubleClicked, this, &MainWindow::onDisableTable);
    connect(ui_->availableTableList, &QListWidget::itemDoubleClicked, this, &MainWindow::onEnableTable);

    // 初期のボタン状態を更新する
    updateTableButtonStates();
}

void MainWindow::loadInputTables() {
    if (!currentProfile_) {
        return;
    }

    // 既存の項目を消去する
    ui_->enabledTableList->clear();
    ui_->availableTableList->clear();

    // 高速照合用の集合を作る
    // 一意性には (名前, 組込フラグ) の組を使用する
    QSet<QPair<QString, bool>> enabledTableKeys;

    // 有効なテーブルを読み込む
    for (int i = 0; i < currentProfile_->enabled_tables_size(); ++i) {
        const auto& enabledTable = currentProfile_->enabled_tables(i);
        QString tableName        = QString::fromStdString(enabledTable.name());
        bool isBuiltIn           = enabledTable.is_built_in();
        enabledTableKeys.insert(QPair<QString, bool>(tableName, isBuiltIn));

        QString displayName = translateTableName(tableName, enabledTable.is_built_in());
        QListWidgetItem* item = new QListWidgetItem(displayName);

        // このテーブルが利用可能か確認する
        bool isAvailable = false;

        for (int j = 0; j < currentConfig_.available_tables_size(); ++j) {
            const auto& availableTable = currentConfig_.available_tables(j);
            if (availableTable.name() == enabledTable.name() &&
                availableTable.is_built_in() == enabledTable.is_built_in()) {
                isAvailable = true;
                break;
            }
        }

        // 状態に応じて項目の見た目を設定する
        if (isBuiltIn) {
            displayName = displayName + " " + tr("[built-in]");
        }

        if (!isAvailable) {
            displayName = displayName + " " + tr("[not found]");
            item->setForeground(notFoundItemColor(ui_->enabledTableList->palette()));
        }

        item->setText(displayName);

        // 元の名前とメタ情報を保持する
        item->setData(Qt::UserRole, tableName);
        item->setData(Qt::UserRole + 1, isBuiltIn);
        item->setData(Qt::UserRole + 2, isAvailable);

        ui_->enabledTableList->addItem(item);
    }

    // 利用可能なテーブルを読み込む (有効化済みを除く)
    for (int i = 0; i < currentConfig_.available_tables_size(); ++i) {
        const auto& availableTable = currentConfig_.available_tables(i);
        QString tableName = QString::fromStdString(availableTable.name());
        bool isBuiltIn = availableTable.is_built_in();
        QPair<QString, bool> tableKey(tableName, isBuiltIn);

        if (!enabledTableKeys.contains(tableKey)) {
            QString displayName = translateTableName(tableName, availableTable.is_built_in());
            QListWidgetItem* item = new QListWidgetItem(displayName);

            if (availableTable.is_built_in()) {
                item->setText(displayName + " " + tr("[built-in]"));
            }

            // メタ情報を保持する
            item->setData(Qt::UserRole, tableName);
            item->setData(Qt::UserRole + 1, availableTable.is_built_in());
            item->setData(Qt::UserRole + 2, true);  // 利用可能

            ui_->availableTableList->addItem(item);
        }
    }

    updateTableButtonStates();
}

void MainWindow::saveInputTables() {
    if (!currentProfile_) {
        return;
    }

    // 既存の有効テーブルを消去する
    currentProfile_->clear_enabled_tables();

    // 有効なテーブルを順序通りに保存する
    for (int i = 0; i < ui_->enabledTableList->count(); ++i) {
        QListWidgetItem* item = ui_->enabledTableList->item(i);
        QString tableName = item->data(Qt::UserRole).toString();
        bool isBuiltIn = item->data(Qt::UserRole + 1).toBool();
        bool isAvailable = item->data(Qt::UserRole + 2).toBool();

        auto* enabledTable = currentProfile_->add_enabled_tables();
        enabledTable->set_name(tableName.toStdString());
        enabledTable->set_is_built_in(isBuiltIn);

        // 利用可能なら利用可能テーブルからファイル名を探す
        if (isAvailable) {
            for (int j = 0; j < currentConfig_.available_tables_size(); ++j) {
                const auto& availableTable = currentConfig_.available_tables(j);
                if (availableTable.name() == tableName.toStdString() &&
                    availableTable.is_built_in() == isBuiltIn) {
                    enabledTable->set_filename(availableTable.filename());
                    break;
                }
            }
        }
    }
}

void MainWindow::onEnableTable() {
    QListWidgetItem* item = ui_->availableTableList->currentItem();
    if (!item) {
        return;
    }

    // 項目を利用可能一覧から有効一覧へ移動する
    int row = ui_->availableTableList->row(item);
    ui_->availableTableList->takeItem(row);
    ui_->enabledTableList->addItem(item);

    updateTableButtonStates();
    saveInputTables();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onDisableTable() {
    QListWidgetItem* item = ui_->enabledTableList->currentItem();
    if (!item) {
        return;
    }

    // テーブルが実際に利用可能な場合のみ利用可能一覧へ戻す
    bool isAvailable = item->data(Qt::UserRole + 2).toBool();

    int row = ui_->enabledTableList->row(item);
    ui_->enabledTableList->takeItem(row);

    if (isAvailable) {
        // 利用可能一覧向けに表示テキストを戻す
        QString tableName = item->data(Qt::UserRole).toString();
        bool isBuiltIn = item->data(Qt::UserRole + 1).toBool();
        QString displayName = translateTableName(tableName, isBuiltIn);

        if (isBuiltIn) {
            item->setText(displayName + " " + tr("[built-in]"));
        }
        else {
            item->setText(displayName);
        }

        item->setForeground(QColor());  // 色を戻す

        ui_->availableTableList->addItem(item);
    }
    else {
        // テーブルが利用可能でなければ項目を削除する
        delete item;
    }

    updateTableButtonStates();
    saveInputTables();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onTableMoveUp() {
    QListWidgetItem* item = ui_->enabledTableList->currentItem();
    if (!item) {
        return;
    }

    int row = ui_->enabledTableList->row(item);
    if (row > 0) {
        ui_->enabledTableList->takeItem(row);
        ui_->enabledTableList->insertItem(row - 1, item);
        ui_->enabledTableList->setCurrentItem(item);
    }

    updateTableButtonStates();
    saveInputTables();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onTableMoveDown() {
    QListWidgetItem* item = ui_->enabledTableList->currentItem();
    if (!item) {
        return;
    }

    int row = ui_->enabledTableList->row(item);
    if (row < ui_->enabledTableList->count() - 1) {
        ui_->enabledTableList->takeItem(row);
        ui_->enabledTableList->insertItem(row + 1, item);
        ui_->enabledTableList->setCurrentItem(item);
    }

    updateTableButtonStates();
    saveInputTables();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onEnabledTableSelectionChanged() { updateTableButtonStates(); }

void MainWindow::onAvailableTableSelectionChanged() {
    updateTableButtonStates();
}

void MainWindow::updateTableButtonStates() {
    QListWidgetItem* enabledItem = ui_->enabledTableList->currentItem();
    QListWidgetItem* availableItem = ui_->availableTableList->currentItem();

    // 選択と位置に応じてボタンの有効 / 無効を切り替える
    ui_->disableTable->setEnabled(enabledItem != nullptr);
    ui_->enableTable->setEnabled(availableItem != nullptr);

    if (enabledItem) {
        int row = ui_->enabledTableList->row(enabledItem);
        ui_->tableMoveUp->setEnabled(row > 0);
        ui_->tableMoveDown->setEnabled(row < ui_->enabledTableList->count() - 1);
    }
    else {
        ui_->tableMoveUp->setEnabled(false);
        ui_->tableMoveDown->setEnabled(false);
    }
}

void MainWindow::setupKeymapLists() {
    // ダブルクリックで一覧間を移動できるようにする
    connect(ui_->enabledKeymapList, &QListWidget::itemDoubleClicked, this, &MainWindow::onDisableKeymap);
    connect(ui_->availableKeymapList, &QListWidget::itemDoubleClicked, this, &MainWindow::onEnableKeymap);

    // 初期のボタン状態を更新する
    updateKeymapButtonStates();
}

void MainWindow::loadKeymaps() {
    if (!currentProfile_) {
        return;
    }

    // 既存の項目を消去する
    ui_->enabledKeymapList->clear();
    ui_->availableKeymapList->clear();

    // 高速照合用の集合を作る
    QSet<QPair<QString, bool>> enabledKeymapKeys;

    // 有効なキーマップを読み込む
    for (int i = 0; i < currentProfile_->enabled_keymaps_size(); ++i) {
        const auto& enabledKeymap = currentProfile_->enabled_keymaps(i);
        QString keymapName = QString::fromStdString(enabledKeymap.name());
        bool isBuiltIn = enabledKeymap.is_built_in();
        enabledKeymapKeys.insert(QPair<QString, bool>(keymapName, isBuiltIn));

        QString displayName = translateKeymapName(keymapName, enabledKeymap.is_built_in());
        QListWidgetItem* item = new QListWidgetItem(displayName);

        // このキーマップが利用可能か確認する
        bool isAvailable = false;

        for (int j = 0; j < currentConfig_.available_keymaps_size(); ++j) {
            const auto& availableKeymap = currentConfig_.available_keymaps(j);
            if (availableKeymap.name() == enabledKeymap.name() &&
                availableKeymap.is_built_in() == enabledKeymap.is_built_in()) {
                isAvailable = true;
                isBuiltIn = availableKeymap.is_built_in();
                break;
            }
        }

        // 状態に応じて項目の見た目を設定する
        if (isBuiltIn) {
            displayName = displayName + " " + tr("[built-in]");
        }

        if (!isAvailable) {
            displayName = displayName + " " + tr("[not found]");
            item->setForeground(notFoundItemColor(ui_->enabledKeymapList->palette()));
        }

        item->setText(displayName);

        // 元の名前とメタ情報を保持する
        item->setData(Qt::UserRole, keymapName);
        item->setData(Qt::UserRole + 1, isBuiltIn);
        item->setData(Qt::UserRole + 2, isAvailable);

        ui_->enabledKeymapList->addItem(item);
    }

    // 利用可能なキーマップを読み込む(有効化済みを除く)
    for (int i = 0; i < currentConfig_.available_keymaps_size(); ++i) {
        const auto& availableKeymap = currentConfig_.available_keymaps(i);
        QString keymapName = QString::fromStdString(availableKeymap.name());
        bool isBuiltIn = availableKeymap.is_built_in();
        QPair<QString, bool> keymapKey(keymapName, isBuiltIn);

        if (!enabledKeymapKeys.contains(keymapKey)) {
            QString displayName = translateKeymapName(keymapName, availableKeymap.is_built_in());
            QListWidgetItem* item = new QListWidgetItem(displayName);

            if (availableKeymap.is_built_in()) {
                item->setText(displayName + " " + tr("[built-in]"));
            }

            // メタ情報を保持する
            item->setData(Qt::UserRole, keymapName);
            item->setData(Qt::UserRole + 1, availableKeymap.is_built_in());
            item->setData(Qt::UserRole + 2, true);  // 利用可能

            ui_->availableKeymapList->addItem(item);
        }
    }

    updateKeymapButtonStates();
}

void MainWindow::saveKeymaps() {
    if (!currentProfile_) {
        return;
    }

    // 既存の有効キーマップを消去する
    currentProfile_->clear_enabled_keymaps();

    // 有効なキーマップを順序通りに保存する
    for (int i = 0; i < ui_->enabledKeymapList->count(); ++i) {
        QListWidgetItem* item = ui_->enabledKeymapList->item(i);
        QString keymapName = item->data(Qt::UserRole).toString();
        bool isBuiltIn = item->data(Qt::UserRole + 1).toBool();
        bool isAvailable = item->data(Qt::UserRole + 2).toBool();

        auto* enabledKeymap = currentProfile_->add_enabled_keymaps();
        enabledKeymap->set_name(keymapName.toStdString());
        enabledKeymap->set_is_built_in(isBuiltIn);

        // 利用可能なら利用可能キーマップからファイル名を探す
        if (isAvailable) {
            for (int j = 0; j < currentConfig_.available_keymaps_size(); ++j) {
                const auto& availableKeymap = currentConfig_.available_keymaps(j);
                if (availableKeymap.name() == keymapName.toStdString() &&
                    availableKeymap.is_built_in() == isBuiltIn) {
                    enabledKeymap->set_filename(availableKeymap.filename());
                    break;
                }
            }
        }
    }
}

void MainWindow::onEnableKeymap() {
    QListWidgetItem* item = ui_->availableKeymapList->currentItem();
    if (!item) {
        return;
    }

    // 項目を利用可能一覧から有効一覧へ移動する
    int row = ui_->availableKeymapList->row(item);
    ui_->availableKeymapList->takeItem(row);
    ui_->enabledKeymapList->addItem(item);

    updateKeymapButtonStates();
    saveKeymaps();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onDisableKeymap() {
    QListWidgetItem* item = ui_->enabledKeymapList->currentItem();
    if (!item) {
        return;
    }

    // キーマップが実際に利用可能な場合のみ利用可能一覧へ戻す
    bool isAvailable = item->data(Qt::UserRole + 2).toBool();

    int row = ui_->enabledKeymapList->row(item);
    ui_->enabledKeymapList->takeItem(row);

    if (isAvailable) {
        // 利用可能一覧向けに表示テキストを戻す
        QString keymapName = item->data(Qt::UserRole).toString();
        bool isBuiltIn = item->data(Qt::UserRole + 1).toBool();
        QString displayName = translateKeymapName(keymapName, isBuiltIn);

        if (isBuiltIn) {
            item->setText(displayName + " " + tr("[built-in]"));
        }
        else {
            item->setText(displayName);
        }

        item->setForeground(QColor());  // 色を戻す

        ui_->availableKeymapList->addItem(item);
    }
    else {
        // キーマップが利用可能でなければ項目を削除する
        delete item;
    }

    updateKeymapButtonStates();
    saveKeymaps();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onKeymapMoveUp() {
    QListWidgetItem* item = ui_->enabledKeymapList->currentItem();
    if (!item) {
        return;
    }

    int row = ui_->enabledKeymapList->row(item);
    if (row > 0) {
        ui_->enabledKeymapList->takeItem(row);
        ui_->enabledKeymapList->insertItem(row - 1, item);
        ui_->enabledKeymapList->setCurrentItem(item);
    }

    updateKeymapButtonStates();
    saveKeymaps();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onKeymapMoveDown() {
    QListWidgetItem* item = ui_->enabledKeymapList->currentItem();
    if (!item) {
        return;
    }

    int row = ui_->enabledKeymapList->row(item);
    if (row < ui_->enabledKeymapList->count() - 1) {
        ui_->enabledKeymapList->takeItem(row);
        ui_->enabledKeymapList->insertItem(row + 1, item);
        ui_->enabledKeymapList->setCurrentItem(item);
    }

    updateKeymapButtonStates();
    saveKeymaps();
    syncAdvancedToBasic();
    recomputeDirtyState();
}

void MainWindow::onEnabledKeymapSelectionChanged() {
    updateKeymapButtonStates();
}

void MainWindow::onAvailableKeymapSelectionChanged() {
    updateKeymapButtonStates();
}

void MainWindow::updateKeymapButtonStates() {
    QListWidgetItem* enabledItem = ui_->enabledKeymapList->currentItem();
    QListWidgetItem* availableItem = ui_->availableKeymapList->currentItem();

    // 選択と位置に応じてボタンの有効 / 無効を切り替える
    ui_->disableKeymap->setEnabled(enabledItem != nullptr);
    ui_->enableKeymap->setEnabled(availableItem != nullptr);

    if (enabledItem) {
        int row = ui_->enabledKeymapList->row(enabledItem);
        ui_->keymapMoveUp->setEnabled(row > 0);
        ui_->keymapMoveDown->setEnabled(row < ui_->enabledKeymapList->count() - 1);
    }
    else {
        ui_->keymapMoveUp->setEnabled(false);
        ui_->keymapMoveDown->setEnabled(false);
    }
}

// Basicタブのイベントハンドラ
void MainWindow::onSubmodeEntryChanged() {
    if (isUpdatingFromAdvanced_) return;

    // 新しいサブモード入口値でcurrentProfileを更新する
    if (currentProfile_) {
        currentProfile_->set_submode_entry_point_chars(ui_->submodeEntryPointChars->text().toStdString());

        // 互換性を確認して警告表示を更新する
        syncAdvancedToBasic();
    }
    recomputeDirtyState();
}

void MainWindow::onBasicInputStyleChanged() {
    if (isUpdatingFromAdvanced_) return;

    // 入力形式に応じて他の選択肢の有効 / 無効を切り替える
    updateKanaModeControls(ui_->mainInputStyle->currentIndex() == 1);

    syncBasicToAdvanced();
    recomputeDirtyState();
}

void MainWindow::onBasicSettingChanged() {
    if (isUpdatingFromAdvanced_) return;

    syncBasicToAdvanced();
    recomputeDirtyState();
}

void MainWindow::resetInputStyleToDefault() {
    // コンボの順次変更で中間状態が何度もAdvancedへ同期されないよう、最後の1回だけ適用する
    isUpdatingFromAdvanced_ = true;
    ui_->mainInputStyle->setCurrentIndex(0);     // ローマ字
    ui_->punctuationStyle->setCurrentIndex(0);   // 句点 + 読点
    ui_->numberStyle->setCurrentIndex(0);        // 全角
    ui_->commonSymbolStyle->setCurrentIndex(0);  // 全角
    ui_->quotationStyle->setCurrentIndex(0);     // 全角引用符
    ui_->bracketStyle->setCurrentIndex(0);       // 和字括弧
    ui_->spaceStyleLabel->setCurrentIndex(0);    // 全角
    isUpdatingFromAdvanced_ = false;

    // 全コントロールを再度有効化する (ローマ字モードに戻すため)
    updateKanaModeControls(false);

    // 警告が出ていた場合は取り除き、Basicタブを操作可能へ戻す
    hideBasicModeWarning();

    // 変更を適用する
    syncBasicToAdvanced();

    // 明示的に再計算する
    // コンボの選択位置が既に既定値でも、Basic→Advanced同期でテーブル / キーマップの順序付き状態が変わる可能性があるため、dirty状態を更新する
    recomputeDirtyState();
}

void MainWindow::syncBasicToAdvanced() {
    if (!currentProfile_) return;

    // Basicタブの選択から完全な置換計画を作り、可用性を先に検証する (トランザクショナル)
    const BasicInputStylePlan plan = buildBasicInputStylePlan(currentBasicSelection(),
                                                              availableKeymapEntries(),
                                                              availableTableEntries());
    if (!plan.ok) {
        // 必要な組み込みキーマップ / テーブルが欠ける間はプロファイルを一切変更しない
        qWarning() << "Basic sync aborted: missing built-in keymaps" << plan.missingKeymaps
                   << "tables" << plan.missingTables;

        // コンボの選択だけ残ると適用されたように誤解されるため、理由を明示して変更前の設定へ戻す
        QStringList missing;
        missing << plan.missingKeymaps << plan.missingTables;
        QMessageBox::warning(this, tr("Input Style Not Applied"),
                             tr("The selected input style cannot be applied because the server does not provide "
                                "the required built-in keymaps or tables (%1). The previous settings are kept.")
                                 .arg(missing.join(QStringLiteral(", "))));

        // 読み取り専用の逆投影で表示を復元する
        // syncAdvancedToBasic() は isUpdatingFromAdvanced_ で守られており、
        // 復元中に設定される currentIndex は onBasicSettingChanged() を発火させないため、計画の再適用は起きない
        syncAdvancedToBasic();
        return;
    }

    // 検証済み計画を一括適用する (一覧の先頭ほど優先度が高い)
    currentProfile_->clear_enabled_keymaps();
    currentProfile_->clear_enabled_tables();
    for (const BasicProfileEntry& entry : plan.keymaps) {
        auto* enabledKeymap = currentProfile_->add_enabled_keymaps();
        enabledKeymap->set_name(entry.name.toStdString());
        enabledKeymap->set_is_built_in(entry.isBuiltin);
        enabledKeymap->set_filename(entry.filename.toStdString());
    }
    for (const BasicProfileEntry& entry : plan.tables) {
        auto* enabledTable = currentProfile_->add_enabled_tables();
        enabledTable->set_name(entry.name.toStdString());
        enabledTable->set_is_built_in(entry.isBuiltin);
        enabledTable->set_filename(entry.filename.toStdString());
    }
    currentProfile_->set_submode_entry_point_chars(plan.submodeEntryPointChars.toStdString());

    // 変更をUIに反映する
    // 無限ループ防止のため一時的にフラグを立てる
    isUpdatingFromAdvanced_ = true;
    ui_->submodeEntryPointChars->setText(QString::fromStdString(currentProfile_->submode_entry_point_chars()));
    isUpdatingFromAdvanced_ = false;

    // Advancedタブの表示を更新する
    loadInputTables();
    loadKeymaps();

    // 明示的なBasic編集でプロファイルは新形式へ書き換わったため、表示専用投影の印を消す
    // かなモードの無効説明は updateKanaModeControls が管理しているので上書きしない
    if (ui_->mainInputStyle->currentIndex() != 1) {
        ui_->bracketStyle->setToolTip(QString());
    }

    updateKanaDigitRowInputUi();
}

void MainWindow::syncAdvancedToBasic() {
    if (!currentProfile_) return;

    isUpdatingFromAdvanced_ = true;

    // Advanced設定 (順序付き有効一覧) をBasic選択値へ逆投影する
    // レガシー設定は表示専用投影であり、明示編集までプロファイルは書き換えない
    const BasicInputStyleProjection projection = projectBasicInputStyle(
        QString::fromStdString(currentProfile_->submode_entry_point_chars()),
        enabledKeymapEntries(),
        enabledTableEntries());

    if (projection.compatible) {
        hideBasicModeWarning();
        setBasicTabEnabled(true);

        ui_->mainInputStyle->setCurrentIndex(projection.selection.mainInputStyle);
        ui_->punctuationStyle->setCurrentIndex(projection.selection.punctuationStyle);
        ui_->numberStyle->setCurrentIndex(projection.selection.numberStyle);
        ui_->commonSymbolStyle->setCurrentIndex(projection.selection.symbolStyle);
        ui_->quotationStyle->setCurrentIndex(projection.selection.quotationStyle);
        ui_->bracketStyle->setCurrentIndex(projection.selection.bracketStyle);
        ui_->spaceStyleLabel->setCurrentIndex(projection.selection.spaceStyle);

        // 入力形式に応じて他の選択肢の有効 / 無効を切り替える
        updateKanaModeControls(projection.selection.isKanaMode());

        // 表示専用投影の印: 括弧コンボに実際の混在挙動と正規化のタイミングを説明する
        // 表示専用はローマ字構成のみなので、かなモードの無効説明 (updateKanaModeControls) には触れない
        if (!projection.selection.isKanaMode()) {
            ui_->bracketStyle->setToolTip(projection.legacyDisplayOnly
                ? tr("Legacy profile: parentheses and braces stay halfwidth while square brackets map to 「」.\n"
                     "Editing any Basic setting applies the selected bracket style.")
                : QString());
        }
    }
    else {
        // 非互換投影では前回の表示専用印を残さない
        ui_->bracketStyle->setToolTip(QString());
        showBasicModeWarning();
        setBasicTabEnabled(false);
        // Basicモードと互換性がない場合は自動でAdvancedタブへ切り替える
        ui_->inputTableConfigModeTabWidget->setCurrentIndex(1);
    }

    updateKanaDigitRowInputUi();

    isUpdatingFromAdvanced_ = false;
}

void MainWindow::updateKanaDigitRowInputUi() {
    // 有効なキーマップに組み込みの[JIS Kana]がある場合のみ操作可能にする
    // 無効化してもチェックの値は変えないため、保存と未保存の判定には影響しない
    ui_->kanaDigitRowInput->setEnabled(hasJisKanaKeymap(enabledKeymapEntries()));
}

void MainWindow::showBasicModeWarning() {
    // まず既存の警告を隠し、重複を防ぐ
    hideBasicModeWarning();

    QVBoxLayout* basicTabLayout = qobject_cast<QVBoxLayout*>(ui_->inputStyleSimpleModeScrollAreaContents->layout());

    if (basicTabLayout) {
        QWidget* warningWidget = createWarningWidget(tr("<b>Warning:</b> Current settings can only "
                                                        "be edited in Advanced "
                                                        "mode."),
                                                     BannerKind::Warning, tr("Reset Input Style"),
                                                     [this]() { resetInputStyleToDefault(); });

        basicTabLayout->insertWidget(0, warningWidget);

        // 警告表示中はBasicタブの全要素を無効化する
        setBasicTabEnabled(false);
    }
}

void MainWindow::hideBasicModeWarning() {
    QVBoxLayout* basicTabLayout = qobject_cast<QVBoxLayout*>(ui_->inputStyleSimpleModeScrollAreaContents->layout());

    if (basicTabLayout) {
        for (int i = basicTabLayout->count() - 1; i >= 0; --i) {
            QLayoutItem* item = basicTabLayout->itemAt(i);
            if (item && item->widget()) {
                QWidget* widget = item->widget();
                // 警告ウィジェットか確認する
                if (widget->objectName() == kWarningBannerObjectName) {
                    basicTabLayout->removeWidget(widget);
                    widget->deleteLater();
                    // 警告を隠したらBasicタブ要素を再度有効化する
                    setBasicTabEnabled(true);

                    // かなモードなら制限を再適用する
                    updateKanaModeControls(ui_->mainInputStyle->currentIndex() == 1);
                    return;
                }
            }
        }
    }
}

void MainWindow::setBasicTabEnabled(bool enabled) {
    ui_->inputStylesGrid->setEnabled(enabled);
    ui_->mainInputStyle->setEnabled(enabled);
    ui_->punctuationStyle->setEnabled(enabled);
    ui_->numberStyle->setEnabled(enabled);
    ui_->commonSymbolStyle->setEnabled(enabled);
    ui_->quotationStyle->setEnabled(enabled);
    ui_->bracketStyle->setEnabled(enabled);
    ui_->spaceStyleLabel->setEnabled(enabled);
}

void MainWindow::updateKanaModeControls(bool isKana) {
    // 数字・記号・引用符・括弧のキーはかなの入力に使用するため、かなモードでは無効化する
    const QList<QComboBox*> restricted = {
        ui_->numberStyle, ui_->commonSymbolStyle,
        ui_->quotationStyle, ui_->bracketStyle};

    for (QComboBox* combo : restricted) {
        combo->setEnabled(!isKana);
        // 無効状態が分かるようツールチップを更新する
        combo->setToolTip(isKana
            ? tr("Not available in Kana mode because these keys type kana.\n"
                 "To type numbers and symbols, press Shift alone to switch to direct input.")
            : QString());
    }
    ui_->punctuationStyle->setToolTip(isKana
        ? tr("Select the punctuation typed with Shift + comma and Shift + period.")
        : QString());
}

BasicInputStyleSelection MainWindow::currentBasicSelection() const {
    BasicInputStyleSelection selection;
    selection.mainInputStyle = ui_->mainInputStyle->currentIndex();
    selection.punctuationStyle = ui_->punctuationStyle->currentIndex();
    selection.numberStyle = ui_->numberStyle->currentIndex();
    selection.symbolStyle = ui_->commonSymbolStyle->currentIndex();
    selection.quotationStyle = ui_->quotationStyle->currentIndex();
    selection.bracketStyle = ui_->bracketStyle->currentIndex();
    selection.spaceStyle = ui_->spaceStyleLabel->currentIndex();
    return selection;
}

QVector<BasicAvailableEntry> MainWindow::availableKeymapEntries() const {
    QVector<BasicAvailableEntry> entries;
    entries.reserve(currentConfig_.available_keymaps_size());
    for (const auto& availableKeymap : currentConfig_.available_keymaps()) {
        entries.append({QString::fromStdString(availableKeymap.name()),
                        availableKeymap.is_built_in(),
                        QString::fromStdString(availableKeymap.filename())});
    }
    return entries;
}

QVector<BasicAvailableEntry> MainWindow::availableTableEntries() const {
    QVector<BasicAvailableEntry> entries;
    entries.reserve(currentConfig_.available_tables_size());
    for (const auto& availableTable : currentConfig_.available_tables()) {
        entries.append({QString::fromStdString(availableTable.name()),
                        availableTable.is_built_in(),
                        QString::fromStdString(availableTable.filename())});
    }
    return entries;
}

QVector<BasicProfileEntry> MainWindow::enabledKeymapEntries() const {
    QVector<BasicProfileEntry> entries;
    if (!currentProfile_) {
        return entries;
    }
    entries.reserve(currentProfile_->enabled_keymaps_size());
    for (const auto& enabledKeymap : currentProfile_->enabled_keymaps()) {
        entries.append({QString::fromStdString(enabledKeymap.name()),
                        enabledKeymap.is_built_in(),
                        QString::fromStdString(enabledKeymap.filename())});
    }
    return entries;
}

QVector<BasicProfileEntry> MainWindow::enabledTableEntries() const {
    QVector<BasicProfileEntry> entries;
    if (!currentProfile_) {
        return entries;
    }
    entries.reserve(currentProfile_->enabled_tables_size());
    for (const auto& enabledTable : currentProfile_->enabled_tables()) {
        entries.append({QString::fromStdString(enabledTable.name()),
                        enabledTable.is_built_in(),
                        QString::fromStdString(enabledTable.filename())});
    }
    return entries;
}

void MainWindow::onCheckAllConversion() {
    ui_->halfwidthKatakanaConversion->setChecked(true);
    ui_->extendedEmojiConversion->setChecked(true);
    ui_->symbolConversion->setChecked(true);
    ui_->commaSeparatedNumCoversion->setChecked(true);
    ui_->calendarConversion->setChecked(true);
    ui_->timeConversion->setChecked(true);
    ui_->mailDomainConversion->setChecked(true);
    ui_->unicodeCodePointConversion->setChecked(true);
    ui_->romanTypographyConversion->setChecked(true);
    ui_->hazkeyVersionConversion->setChecked(true);
    ui_->relativeDateConversion->setChecked(true);
    ui_->useAddressDict->setChecked(true);
    ui_->useEngineeringDict->setChecked(true);
    ui_->usePostalCodeConversion->setChecked(true);
    ui_->useTypoCorrection->setChecked(true);
}

void MainWindow::onUncheckAllConversion() {
    ui_->halfwidthKatakanaConversion->setChecked(false);
    ui_->extendedEmojiConversion->setChecked(false);
    ui_->symbolConversion->setChecked(false);
    ui_->commaSeparatedNumCoversion->setChecked(false);
    ui_->calendarConversion->setChecked(false);
    ui_->timeConversion->setChecked(false);
    ui_->mailDomainConversion->setChecked(false);
    ui_->unicodeCodePointConversion->setChecked(false);
    ui_->romanTypographyConversion->setChecked(false);
    ui_->hazkeyVersionConversion->setChecked(false);
    ui_->relativeDateConversion->setChecked(false);
    ui_->useAddressDict->setChecked(false);
    ui_->useEngineeringDict->setChecked(false);
    ui_->usePostalCodeConversion->setChecked(false);
    ui_->useTypoCorrection->setChecked(false);
}

void MainWindow::onClearLearningData() {
    if (!currentProfile_) {
        QMessageBox::warning(this, tr("Error"), tr("No configuration profile loaded."));
        return;
    }

    // 確認ダイアログを表示する
    QMessageBox::StandardButton reply = QMessageBox::question(this, tr("Clear Input History"),
                                                              tr("Are you sure you want to clear all input history data? This action "
                                                                 "cannot be undone."),
                                                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No);

    if (reply == QMessageBox::Yes) {
        // サーバコネクターで履歴を消去する
        const std::string profileId = currentProfile_->profile_id();
        const auto call = runServerCallAsync(
            this, tr("Clearing input history..."),
            [this, profileId]() { return server_.clearAllHistory(profileId); });
        if (call.aborted()) {
            return;
        }

        if (call.completed() && call.value.value_or(false)) {
            QMessageBox::information(this, tr("Success"), tr("Input history has been cleared successfully."));
        }
        else {
            QMessageBox::critical(this, tr("Error"), tr("Failed to clear input history. Please check your "
                                                        "connection to the hazkey-community-server."));
        }
    }
}

void MainWindow::onSelectiveLearningHistory() {
    if (!currentProfile_) {
        QMessageBox::warning(this, tr("Error"), tr("No configuration profile loaded."));
        return;
    }

    if (!learningHistoryDialog_) {
        learningHistoryDialog_ = new LearningHistoryDialog(&server_,
                                                           {currentProfile_->profile_id(), currentProfile_->use_profile_independent_history()},
                                                           this);
        learningHistoryDialog_->setAttribute(Qt::WA_DeleteOnClose);
    }

    learningHistoryDialog_->show();
    learningHistoryDialog_->raise();
    learningHistoryDialog_->activateWindow();
}

QString MainWindow::translateKeymapName(const QString& keymapName,
                                        bool isBuiltin) {
    if (!isBuiltin) {
        return keymapName;
    }

    if (keymapName == "JIS Kana") {
        return tr("JIS Kana");
    }
    else if (keymapName == "Japanese Symbol") {
        return tr("Japanese Symbol");
    }
    else if (keymapName == "Fullwidth Period") {
        return tr("Fullwidth Period");
    }
    else if (keymapName == "Fullwidth Comma") {
        return tr("Fullwidth Comma");
    }
    else if (keymapName == "Fullwidth Number") {
        return tr("Fullwidth Number");
    }
    else if (keymapName == "Fullwidth Symbol") {
        return tr("Fullwidth Symbol");
    }
    else if (keymapName == "Fullwidth Basic Symbol") {
        return tr("Fullwidth Basic Symbol");
    }
    else if (keymapName == "Fullwidth Quotation") {
        return tr("Fullwidth Quotation");
    }
    else if (keymapName == "Typographic Quotation") {
        return tr("Typographic Quotation");
    }
    else if (keymapName == "Japanese Bracket") {
        return tr("Japanese Bracket");
    }
    else if (keymapName == "Fullwidth Bracket") {
        return tr("Fullwidth Bracket");
    }
    else if (keymapName == "Halfwidth Bracket") {
        return tr("Halfwidth Bracket");
    }
    else if (keymapName == "Fullwidth Space") {
        return tr("Fullwidth Space");
    }
    else if (keymapName == "JIS Kana Fullwidth Period") {
        return tr("JIS Kana Fullwidth Period");
    }
    else if (keymapName == "JIS Kana Fullwidth Comma") {
        return tr("JIS Kana Fullwidth Comma");
    }

    return keymapName;
}

QString MainWindow::translateTableName(const QString& tableName,
                                       bool isBuiltin) {
    if (!isBuiltin) {
        return tableName;
    }

    if (tableName == "Romaji") {
        return tr("Romaji");
    }
    else if (tableName == "Kana") {
        return tr("Kana");
    }

    return tableName;
}

QWidget* MainWindow::zenzaiDialogParent() const {
    return zenzaiModelDialog_ ? static_cast<QWidget*>(zenzaiModelDialog_.data())
                              : static_cast<QWidget*>(const_cast<MainWindow*>(this));
}

void MainWindow::refreshZenzaiDialogButtonStates() {
    if (!zenzaiModelDialog_) return;

    // ダウンロード中、または応答の確立直前の短い区間は、ダイアログ内の全コントロールをロックする
    const bool locked = currentDownload_ != nullptr || zenzaiDownloadPending_;
    const QString activeKey = ZenzaiModelManager::getActiveModelKey();

    // ダイアログは固定の完全性スナップショットを持つ
    // ディスクI/Oはダイアログ構築時か、確定したディスク変更の直後にのみ行う
    const auto rows = zenzaiModelDialog_->findChildren<ZenzaiFamilyRow*>();
    for (ZenzaiFamilyRow* row : rows) {
        row->refreshState(locked, activeKey);
    }

    // OKボタンとキャンセルボタン
    QDialogButtonBox* bb = zenzaiModelDialog_->findChild<QDialogButtonBox*>();
    if (bb) {
        if (bb->button(QDialogButtonBox::Ok)) {
            QButtonGroup* group = zenzaiModelDialog_->findChild<QButtonGroup*>();
            const auto selection = currentZenzaiDialogSelection(group);
            const bool selectedArtifactDownloaded =
                isZenzaiSelectionActivatable(availableZenzaiModelFamilies(),
                                             zenzaiDownloadedSnapshot_, selection);
            bb->button(QDialogButtonBox::Ok)->setEnabled(selectedArtifactDownloaded && !locked);
        }

        if (bb->button(QDialogButtonBox::Cancel)) {
            // キャンセル: ダウンロード実行中は無効
            bb->button(QDialogButtonBox::Cancel)->setEnabled(!locked);
        }
    }
}

void MainWindow::refreshZenzaiDownloadedSnapshot() {
    zenzaiDownloadedSnapshot_ = ZenzaiModelManager::downloadedModelKeys(availableZenzaiModels());
}

MainWindow::~MainWindow() {
    if (currentDownload_) {
        currentDownload_->abort();
        currentDownload_->deleteLater();
    }
    discardPartialDownload();

    if (downloadProgressDialog_) {
        delete downloadProgressDialog_;
    }

    delete ui_;
}

void MainWindow::closeEvent(QCloseEvent* event) {
    server_.cancelPendingTransaction();
    QWidget::closeEvent(event);
}

void MainWindow::onDownloadZenzaiModel() {
    if (openingZenzaiModelDialog_) {
        return;
    }

    QScopedValueRollback<bool> openingGuard(openingZenzaiModelDialog_, true);

    const QVector<ZenzaiModelOption>& models = availableZenzaiModels();
    if (models.isEmpty()) {
        QMessageBox::critical(this, tr("Download Error"), tr("No neural conversion models are configured."));
        return;
    }

    {
        QProgressDialog waitDialog(tr("Checking downloaded neural conversion models..."), QString(), 0, 0, this);
        waitDialog.setWindowModality(Qt::WindowModal);
        waitDialog.setMinimumDuration(0);
        waitDialog.setCancelButton(nullptr);
        waitDialog.setAutoReset(false);
        waitDialog.setAutoClose(false);

        OverrideCursorGuard cursorGuard;
        waitDialog.show();

        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents | QEventLoop::ExcludeSocketNotifiers);

        ZenzaiModelManager::migrateLegacyModel();
        refreshZenzaiDownloadedSnapshot();
        waitDialog.close();
    }

    while (true) {
        QDialog dialog(this);
        zenzaiModelDialog_ = &dialog;
        dialog.setWindowTitle(tr("Manage neural conversion models"));
        QVBoxLayout* dialogLayout = new QVBoxLayout(&dialog);

        QLabel* introLabel = new QLabel(tr("Select a downloaded model to use, or download a new one:"), &dialog);
        introLabel->setWordWrap(true);
        dialogLayout->addWidget(introLabel);

        QButtonGroup* group = new QButtonGroup(&dialog);
        group->setExclusive(true);

        // モデルの行はスクロール領域へ並べ、行が増えてもダイアログの縦幅が画面を超えないようにする
        QScrollArea* rowsScrollArea = new QScrollArea(&dialog);
        rowsScrollArea->setObjectName("zenzaiModelRowsScrollArea");
        rowsScrollArea->setWidgetResizable(true);
        rowsScrollArea->setFrameShape(QFrame::NoFrame);
        rowsScrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        QWidget* rowsContainer = new QWidget(rowsScrollArea);
        QVBoxLayout* rowsLayout = new QVBoxLayout(rowsContainer);
        rowsLayout->setContentsMargins(0, 0, 0, 0);

        const QVector<ZenzaiModelFamily>& families = availableZenzaiModelFamilies();
        QVector<ZenzaiFamilyRow*> rows;
        QString activeKey = ZenzaiModelManager::getActiveModelKey();
        int defaultFamilyIndex = -1;

        // 系列ごとに1行
        // 複数バリアント系列 (jinen-v2) では量子化が選択でき、単一バリアント系列 (zenz) は従来通りの見た目になる
        for (int i = 0; i < families.size(); ++i) {
            const ZenzaiModelFamily& family = families[i];
            if (family.variants.isEmpty()) {
                continue;
            }

            ZenzaiFamilyRow* row = new ZenzaiFamilyRow(family, zenzaiDownloadedSnapshot_, rowsContainer);
            row->setObjectName("row_" + family.familyKey);
            rows.append(row);
            group->addButton(row->radioButton(), i);

            // 有効なダウンロード済みバリアントがこの系列に属していればそれを、
            // 無ければこの系列の先頭のダウンロード済みバリアントを事前選択する。
            int preselect = -1;
            for (int v = 0; v < family.variants.size(); ++v) {
                if (!zenzaiDownloadedSnapshot_.contains(family.variants[v].key)) {
                    continue;
                }

                if (preselect == -1 || family.variants[v].key == activeKey) {
                    preselect = v;
                }
            }

            if (preselect >= 0) {
                row->setVariantIndex(preselect);
                if (defaultFamilyIndex == -1 || row->artifact().key == activeKey) {
                    defaultFamilyIndex = i;
                }
            }

            connect(row, &ZenzaiFamilyRow::downloadRequested, this, [this](const QString& key) { beginZenzaiModelDownload(key); });
            connect(row, &ZenzaiFamilyRow::deleteRequested, this, [this, &dialog](const QString& key) {
                requestZenzaiModelDeletion(key, &dialog);
            });
            connect(row, &ZenzaiFamilyRow::boundVariantChanged, this,
                    [this](const QString&) { refreshZenzaiDialogButtonStates(); });

            row->refreshState(currentDownload_ != nullptr || zenzaiDownloadPending_, activeKey);
            rowsLayout->addWidget(row);
        }

        rowsLayout->addStretch(1);
        rowsScrollArea->setWidget(rowsContainer);
        dialogLayout->addWidget(rowsScrollArea, 1);

        // 全行の追加後に既定のラジオ選択を適用する
        if (defaultFamilyIndex >= 0) {
            QAbstractButton* defaultRb = group->button(defaultFamilyIndex);
            if (defaultRb) {
                defaultRb->setChecked(true);
            }
        }

        QDialogButtonBox* buttons = new QDialogButtonBox(
            QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
        buttons->button(QDialogButtonBox::Ok)->setText(tr("OK"));

        // OKボタン: 選択行に束縛中のアーティファクトを有効化する
        bool applicationQuitting = false;
        connect(buttons->button(QDialogButtonBox::Ok), &QPushButton::clicked,
                this, [this, group, rows, &dialog, &applicationQuitting]() {
                    int selectedIdx = group->checkedId();
                    if (selectedIdx < 0 || selectedIdx >= rows.size()) {
                        dialog.reject();
                        return;
                    }
                    const ZenzaiModelOption& chosen = rows[selectedIdx]->artifact();

                    // リンク作成の前に、モデルファイルのサイズとSHA256をカタログ値と再照合する
                    // 巨大ファイルを読むため作業スレッドで行う (ラムダにはウィジェットを渡さない)
                    // 検証からリンク作成・サーバ読込までの差し替えは防がない (同一UID前提の多層防御)
                    // 待機ダイアログを即座に表示し、検証中にこのダイアログの[キャンセル]を押せないようにする
                    // (猶予中にキャンセルされても、検証の完了後に有効化へ進んでしまうため)
                    const auto verification = runServerCallAsync(
                        &dialog, tr("Verifying model file..."),
                        [model = chosen]() {
                            return ZenzaiModelManager::verifyModelFileIntegrity(model);
                        },
                        0);
                    if (verification.aborted()) {
                        applicationQuitting = true;
                        return;
                    }
                    if (!verification.completed()) {
                        return;
                    }
                    if (!verification.value.value_or(false)) {
                        QMessageBox::critical(
                            &dialog, tr("Error"),
                            tr("The model file failed integrity verification. "
                               "Please delete it and download the model again."));
                        return;
                    }

                    if (ZenzaiModelManager::activateModel(chosen.key)) {
                        const ZenzaiReloadOutcome outcome = reloadZenzaiModelAsync(&dialog);
                        if (outcome == ZenzaiReloadOutcome::Aborted) {
                            // アプリケーション終了中は、ダイアログへ一切触れずに戻る
                            applicationQuitting = true;
                            return;
                        }

                        if (outcome != ZenzaiReloadOutcome::Succeeded) {
                            QMessageBox::warning(&dialog, tr("Neural Conversion Model Warning"),
                                                 tr("The selected model is active, but neural conversion could not finish loading it."));
                        }

                        dialog.accept();
                    }
                    else {
                        QMessageBox::critical(&dialog, tr("Error"), tr("Failed to activate model."));
                    }
                });

        connect(buttons->button(QDialogButtonBox::Cancel), &QPushButton::clicked,
                this, [this, &dialog]() {
                    // ダウンロード実行中は閉じるのを抑止する。
                    if (currentDownload_) return;
                    dialog.reject();
                });

        dialogLayout->addWidget(buttons);
        refreshZenzaiDialogButtonStates();

        // 行が横に切れないよう、スクロール領域の幅は行の最小幅に縦スクロールバーの幅を加える
        // 収まらない行は縦スクロールバーで表示する
        rowsScrollArea->setMinimumWidth(rowsContainer->minimumSizeHint().width() +
                                        rowsScrollArea->verticalScrollBar()->sizeHint().width());
        dialog.resize(700, 700);

        dialog.exec();
        zenzaiModelDialog_ = nullptr;
        rows.clear();
        if (applicationQuitting) {
            // 終了中は、サーバ問い合わせやUI更新をせずに抜ける
            zenzaiDownloadedSnapshot_.clear();
            return;
        }

        // [OK]/[キャンセル]ボタンのいずれでもループを抜ける
        // モデルを有効化した可能性があるため (削除はその場で反映済み)、Zenzaiランタイムのメタデータのみを更新する
        // プロファイル由来ウィジェットと未保存の編集内容には触れず、更新に失敗しても警告表示はそのまま残す
        const auto runtimeCall = runServerCallAsync(
            this, tr("Loading configuration..."),
            [this]() { return server_.getConfig(); });
        if (runtimeCall.aborted()) {
            // アプリケーション終了中は、UI更新をせずに抜ける
            zenzaiDownloadedSnapshot_.clear();
            return;
        }
        if (runtimeCall.completed() && runtimeCall.value->has_value()) {
            const auto& runtimeConfig = runtimeCall.value->value();
            currentConfig_.set_zenzai_model_available(
                runtimeConfig.zenzai_model_available());
            currentConfig_.set_zenzai_model_path(
                runtimeConfig.zenzai_model_path());
            currentConfig_.mutable_available_zenzai_backend_devices()->CopyFrom(
                runtimeConfig.available_zenzai_backend_devices());
            currentConfig_.set_zenzai_gpu_probe_fallback(
                runtimeConfig.zenzai_gpu_probe_fallback());
            currentConfig_.set_zenzai_gpu_crash_fallback(
                runtimeConfig.zenzai_gpu_crash_fallback());
            updateZenzaiAvailabilityUi();
        }
        zenzaiDownloadedSnapshot_.clear();
        return;
    }
}

void MainWindow::beginZenzaiModelDownload(const QString& key) {
    const ZenzaiModelOption* selectedModel = findZenzaiModelByKey(key);
    if (!selectedModel) {
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"),
                              tr("Selected neural conversion model is no longer available."));
        refreshZenzaiDialogButtonStates();
        return;
    }

    // 旧形式カスタムモデルの確認と応答の確立が走る間は全コントロールをロックする
    // currentDownload_は未設定のため、zenzaiDownloadPending_がロックを担う
    zenzaiDownloadPending_ = true;
    refreshZenzaiDialogButtonStates();

    // ダウンロード前に旧形式カスタムモデルを確認する
    QString legacyPath = ZenzaiModelManager::getSymlinkPath();
    QFileInfo legacyInfo(legacyPath);
    if (legacyInfo.exists() && !legacyInfo.isSymLink()) {
        QMessageBox::StandardButton reply = QMessageBox::question(
            zenzaiDialogParent(), tr("Preserve Custom Model"),
            tr("A custom neural conversion model \"zenzai.gguf\" already exists.\n"
               "Do you want to preserve it before downloading a new one?"),
            QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel);

        if (reply == QMessageBox::Cancel || reply == QMessageBox::No) {
            // ボタン状態を戻す (ダウンロードは開始していない)
            zenzaiDownloadPending_ = false;
            refreshZenzaiDialogButtonStates();
            return;
        }

        if (reply == QMessageBox::Yes) {
            QString sha = ZenzaiModelManager::calculateSHA256(legacyPath);
            QString shaPrefix = sha.left(8);
            QString newName = QString("legacy-custom-%1.gguf").arg(shaPrefix);
            QString newPath = ZenzaiModelManager::getModelsDir() + "/" + newName;
            QDir().mkpath(ZenzaiModelManager::getModelsDir());

            if (!QFile::rename(legacyPath, newPath)) {
                QMessageBox::critical(zenzaiDialogParent(), tr("Error"), tr("Failed to preserve custom model."));
                // ボタン状態を戻す (ダウンロードは開始していない)
                zenzaiDownloadPending_ = false;
                refreshZenzaiDialogButtonStates();
                return;
            }
        }
    }

    // 選択を保持する
    currentDownloadUrl_ = selectedModel->url;
    currentDownloadExpectedSha256_ = selectedModel->sha256;
    currentDownloadExpectedBytes_ = selectedModel->expectedBytes;
    currentDownloadKey_ = selectedModel->key;

    // ストリーミング状態を初期化する (一時ファイルと増分ハッシュは初回readyReadで遅延生成する)
    downloadReceivedBytes_ = 0;
    downloadFileError_.clear();

    // --- Major 3: 正しい初期化順序 ---
    // 1. 応答を先に作り、イベント処理呼び出し(例: setValue)が再入する前に
    //    currentDownload_を設定する。
    //    停滞した転送は30秒で中断し (TimeoutError)、302応答は安全な範囲で追随し、
    //    削除直後の再取得で古いkeep-alive接続に張り付かないよう取得前に破棄する。
    QUrl dlUrl(currentDownloadUrl_);
    QNetworkRequest request(dlUrl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(30000);
    networkManager_->clearAccessCache();
    currentDownload_ = networkManager_->get(request);

    connect(currentDownload_, &QNetworkReply::readyRead, this, &MainWindow::onDownloadReadyRead);
    connect(currentDownload_, &QNetworkReply::downloadProgress, this, &MainWindow::onDownloadProgress);
    connect(currentDownload_, &QNetworkReply::finished, this, &MainWindow::onDownloadFinished);
    connect(currentDownload_, QOverload<QNetworkReply::NetworkError>::of(&QNetworkReply::errorOccurred), this, &MainWindow::onDownloadError);

    // 応答がダイアログのロックを引き継いだため、pending番兵を解除する
    zenzaiDownloadPending_ = false;

    // 2. 次に進捗ダイアログを構築する (親はMainWindow)
    downloadProgressDialog_ = new QProgressDialog(tr("Downloading neural conversion model..."), tr("Cancel"), 0, 100, this);
    downloadProgressDialog_->setWindowModality(Qt::WindowModal);
    downloadProgressDialog_->setMinimumDuration(0);
    // 検証完了前に進捗100で自動クローズ / リセットしないよう抑止する
    downloadProgressDialog_->setAutoClose(false);
    downloadProgressDialog_->setAutoReset(false);
    downloadProgressDialog_->resize(450, 200);

    connect(downloadProgressDialog_, &QProgressDialog::canceled, this, [this]() {
        if (currentDownload_) {
            currentDownload_->abort();
        }});

    // 3. 表示 / setValueは最後に行う (イベントを回す可能性がある)
    downloadProgressDialog_->show();
    downloadProgressDialog_->setValue(0);
}

ZenzaiReloadOutcome MainWindow::reloadZenzaiModelAsync(QWidget* dialogParent) {
    // 再読込はモデル読込を伴い長くかかるため、待機ダイアログは即座に表示する
    const auto call = runServerCallAsync(
        dialogParent, tr("Loading neural conversion model..."),
        [this]() { return server_.reloadZenzaiModel(); }, 0);
    if (call.aborted()) {
        return ZenzaiReloadOutcome::Aborted;
    }
    // Busy (他のサーバ呼び出しの実行中) は失敗として扱う
    return call.completed() && call.value.value_or(false) ? ZenzaiReloadOutcome::Succeeded
                                                          : ZenzaiReloadOutcome::Failed;
}

void MainWindow::requestZenzaiModelDeletion(const QString& key, QDialog* dialog) {
    const ZenzaiModelOption* model = findZenzaiModelByKey(key);
    if (!model) {
        QMessageBox::critical(zenzaiDialogParent(), tr("Error"), tr("Selected neural conversion model is no longer available."));
        return;
    }

    const QString displayName = model->displayName;
    QMessageBox::StandardButton reply = QMessageBox::question(
        dialog ? static_cast<QWidget*>(dialog) : zenzaiDialogParent(), tr("Delete Model"),
        tr("Are you sure you want to delete the model \"%1\"?").arg(displayName),
        QMessageBox::Yes | QMessageBox::No);
    if (reply != QMessageBox::Yes) {
        return;
    }

    QButtonGroup* group = dialog ? dialog->findChild<QButtonGroup*>() : nullptr;
    const std::optional<ZenzaiDialogSelection> previousSelection =
        currentZenzaiDialogSelection(group);
    const QString activeKey = ZenzaiModelManager::getActiveModelKey();
    const bool wasActive = activeKey == key;
    if (ZenzaiModelManager::deleteModel(key)) {
        if (wasActive) {
            const ZenzaiReloadOutcome outcome = reloadZenzaiModelAsync(
                dialog ? static_cast<QWidget*>(dialog) : zenzaiDialogParent());
            if (outcome == ZenzaiReloadOutcome::Aborted) {
                // アプリケーション終了中は、ダイアログへ一切触れずに戻る
                return;
            }
        }

        if (dialog) {
            refreshZenzaiDownloadedSnapshot();

            const std::optional<ZenzaiDialogSelection> reconciled =
                reconcileZenzaiDialogSelection(availableZenzaiModelFamilies(),
                                               zenzaiDownloadedSnapshot_, key,
                                               previousSelection, activeKey);
            const bool selectionChanged =
                previousSelection.has_value() != reconciled.has_value() ||
                (previousSelection.has_value() && reconciled.has_value() &&
                 (previousSelection->familyIndex != reconciled->familyIndex ||
                  previousSelection->variantIndex != reconciled->variantIndex));

            if (selectionChanged) {
                if (!reconciled.has_value()) {
                    clearZenzaiDialogSelection(group);
                }
                else {
                    QAbstractButton* replacementButton = group
                        ? group->button(reconciled->familyIndex)
                        : nullptr;
                    ZenzaiFamilyRow* replacementRow = replacementButton
                        ? qobject_cast<ZenzaiFamilyRow*>(replacementButton->parentWidget())
                        : nullptr;
                    if (replacementRow) {
                        // onDownloadFinishedと同じ順序で、束縛を更新してからチェックする
                        replacementRow->setVariantIndex(reconciled->variantIndex);
                        refreshZenzaiDialogButtonStates();
                        replacementButton->setChecked(true);
                    }
                    else {
                        clearZenzaiDialogSelection(group);
                    }
                }
            }

            refreshZenzaiDialogButtonStates();
        }
    }
    else {
        QMessageBox::critical(dialog ? static_cast<QWidget*>(dialog) : zenzaiDialogParent(), tr("Error"), tr("Failed to delete model."));
    }
}

void MainWindow::onDownloadProgress(qint64 bytesReceived, qint64 bytesTotal) {
    // ガード: 古い応答からのシグナルを無視する
    if (qobject_cast<QNetworkReply*>(sender()) != currentDownload_) return;

    if (currentDownload_ && downloadExceedsSizeLimit(bytesReceived, bytesTotal,
                                                     currentDownloadExpectedBytes_)) {
        downloadFileError_ = tr("The download exceeds the allowed model size.");
        currentDownload_->abort();
        return;
    }
    if (!downloadProgressDialog_) return;

    if (bytesTotal <= 0) {
        // 総量不明の間は不確定表示にし、受信量だけを示す (0%貼り付きを避ける)
        downloadProgressDialog_->setRange(0, 0);
        const double receivedMB = bytesReceived / 1024.0 / 1024.0;
        downloadProgressDialog_->setLabelText(
            tr("Downloading neural conversion model... %1 MB received").arg(receivedMB, 0, 'f', 2));
        return;
    }

    // 総量が判明したら確定表示に戻す (不確定表示からの復帰を含む)
    if (downloadProgressDialog_->minimum() == 0 && downloadProgressDialog_->maximum() == 0) {
        downloadProgressDialog_->setRange(0, 100);
    }
    int progress = static_cast<int>((bytesReceived * 100) / bytesTotal);
    downloadProgressDialog_->setValue(progress);

    // ダウンロード量をMB表示する
    double receivedMB = bytesReceived / 1024.0 / 1024.0;
    double totalMB = bytesTotal / 1024.0 / 1024.0;
    downloadProgressDialog_->setLabelText(tr("Downloading neural conversion model... %1 MB / %2 MB").arg(receivedMB, 0, 'f', 2).arg(totalMB, 0, 'f', 2));
}

void MainWindow::onDownloadReadyRead() {
    // ガード: 古い応答からのシグナルを無視する
    QNetworkReply* reply = qobject_cast<QNetworkReply*>(sender());
    if (reply != currentDownload_ || !currentDownload_) return;

    // 遅延生成: 初回断片で保存先の検証と一時ファイルの作成を行う
    if (downloadTempFd_ < 0 && !ensureDownloadStream()) {
        currentDownload_->abort();
        return;
    }

    const QByteArray chunk = currentDownload_->readAll();
    if (chunk.isEmpty()) return;
    if (downloadExceedsSizeLimit(downloadReceivedBytes_ + chunk.size(), -1,
                                 currentDownloadExpectedBytes_)) {
        downloadFileError_ = tr("The download exceeds the allowed model size.");
        currentDownload_->abort();
        return;
    }
    if (!writeDownloadChunk(chunk)) {
        currentDownload_->abort();
        return;
    }
}

bool MainWindow::writeDownloadChunk(const QByteArray& chunk) {
    qint64 written = 0;
    while (written < chunk.size()) {
        const ssize_t count = ::write(downloadTempFd_, chunk.constData() + written,
                                      static_cast<size_t>(chunk.size() - written));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (downloadFileError_.isEmpty()) {
                downloadFileError_ = QString::fromLocal8Bit(std::strerror(errno));
            }
            return false;
        }
        written += count;
    }
    downloadReceivedBytes_ += chunk.size();
    return true;
}

bool MainWindow::ensureDownloadStream() {
    if (downloadTempFd_ >= 0) return true;
    if (currentDownloadKey_.isEmpty()) return false;

    // 保存先が自UID所有の実ディレクトリでなければ、ダウンロードを中止する (group/other書込権限は外す)
    QString detail;
    downloadDirectoryFd_ = openVerifiedModelDirectory(ZenzaiModelManager::getModelsDir(), &detail);
    if (downloadDirectoryFd_ < 0) {
        downloadFileError_ = tr("The model directory is not safe to use (%1)").arg(detail);
        return false;
    }

    // 0600の新規ファイルとして作成する。古い一時ファイルやリンクは、リンク自体を外す
    downloadTempName_ = QFileInfo(ZenzaiModelManager::getModelPath(currentDownloadKey_)).fileName() +
                        QStringLiteral(".tmp");
    downloadTempFd_ = createPrivateTemporaryFile(downloadDirectoryFd_, downloadTempName_, &detail);
    if (downloadTempFd_ < 0) {
        downloadFileError_ = detail;
        closeDownloadStream();
        return false;
    }
    return true;
}

void MainWindow::closeDownloadStream() {
    if (downloadTempFd_ >= 0) {
        ::close(downloadTempFd_);
        downloadTempFd_ = -1;
    }
    if (downloadDirectoryFd_ >= 0) {
        ::close(downloadDirectoryFd_);
        downloadDirectoryFd_ = -1;
    }
    downloadTempName_.clear();
}

void MainWindow::discardPartialDownload() {
    // 検証済みディレクトリの記述子経由で一時ファイル名だけを外す (パス名を再解決しない)
    if (downloadDirectoryFd_ >= 0 && !downloadTempName_.isEmpty()) {
        ::unlinkat(downloadDirectoryFd_, QFile::encodeName(downloadTempName_).constData(), 0);
    }
    closeDownloadStream();
    downloadReceivedBytes_ = 0;
    downloadFileError_.clear();
}

void MainWindow::onDownloadFinished() {
    // ガード: 古い応答からのシグナルを無視する
    if (qobject_cast<QNetworkReply*>(sender()) != currentDownload_) return;

    if (!currentDownload_) return;

    // ヘルパー: ダウンロード単位の状態を消去し、ダイアログのボタン状態を戻す
    auto clearAndRefresh = [this]() {
        currentDownloadUrl_.clear();
        currentDownloadExpectedSha256_.clear();
        currentDownloadExpectedBytes_ = 0;
        currentDownloadKey_.clear();
        zenzaiDownloadPending_ = false;
        refreshZenzaiDialogButtonStates();
    };

    // 進捗ダイアログを閉じる
    if (downloadProgressDialog_) {
        downloadProgressDialog_->deleteLater();
        downloadProgressDialog_ = nullptr;
    }

    // ネットワークエラーを確認する (onDownloadErrorで報告済み)
    if (currentDownload_->error() != QNetworkReply::NoError) {
        discardPartialDownload();
        currentDownload_->deleteLater();
        currentDownload_ = nullptr;
        // onDownloadError側でclearAndRefresh相当の処理を呼んだため、ここでは戻るだけ
        return;
    }

    // 応答に残る未読分を回収する (readyRead未発火の末尾断片があり得る)
    if (!ensureDownloadStream()) {
        const QString saveError = downloadFileError_;
        discardPartialDownload();
        currentDownload_->deleteLater();
        currentDownload_ = nullptr;
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"), tr("Failed to save model file: %1").arg(saveError));
        clearAndRefresh();
        return;
    }
    const QByteArray tail = currentDownload_->readAll();
    if (!tail.isEmpty()) {
        if (downloadExceedsSizeLimit(downloadReceivedBytes_ + tail.size(), -1,
                                     currentDownloadExpectedBytes_)) {
            if (downloadFileError_.isEmpty()) {
                downloadFileError_ = tr("The download exceeds the allowed model size.");
            }
        } else {
            writeDownloadChunk(tail);
        }
    }
    currentDownload_->deleteLater();
    currentDownload_ = nullptr;

    // 書出し失敗は検証前に保存エラーとして扱う
    if (!downloadFileError_.isEmpty()) {
        const QString saveError = downloadFileError_;
        discardPartialDownload();
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"), tr("Failed to save model file: %1").arg(saveError));
        clearAndRefresh();
        return;
    }

    const ZenzaiModelOption* downloadedModel =
        findZenzaiModelByKey(currentDownloadKey_);
    if (!downloadedModel) {
        discardPartialDownload();
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"),
                              tr("Selected neural conversion model is no longer available."));
        clearAndRefresh();
        return;
    }

    // 受信時の増分ハッシュは使わない。確定の直前に、書き出した同じ記述子の実バイト列から
    // サイズとSHA256を再計算して検証する
    const QString finalName = QFileInfo(ZenzaiModelManager::getModelPath(downloadedModel->key)).fileName();
    const StreamedModelFinalization finalization = finalizeStreamedModelDownload(
        downloadDirectoryFd_, downloadTempName_, finalName, downloadTempFd_,
        currentDownloadExpectedBytes_, currentDownloadExpectedSha256_);
    closeDownloadStream();

    if (finalization.validation == ModelDownloadValidation::SizeMismatch) {
        QMessageBox::critical(
            zenzaiDialogParent(), tr("Download Error"),
            tr("Downloaded file verification failed. Size mismatch.\n"
               "Expected: %1 bytes\n"
               "Got: %2 bytes")
                .arg(currentDownloadExpectedBytes_)
                .arg(finalization.diskBytes));
        clearAndRefresh();
        return;
    }

    if (finalization.validation == ModelDownloadValidation::ChecksumMismatch) {
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"),
                              tr("Downloaded file verification failed. Checksum mismatch.\n"
                                 "Expected: %1\n"
                                 "Got: %2").arg(currentDownloadExpectedSha256_).arg(finalization.diskSha256Hex));
        clearAndRefresh();
        return;
    }

    if (!finalization.committed) {
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"),
                              tr("Failed to save model file: %1").arg(finalization.errorMessage));
        clearAndRefresh();
        return;
    }

    // --- 成功経路 ---
    // 状態消去の前にダウンロードしたキーを保存する
    const QString downloadedKey = downloadedModel->key;
    refreshZenzaiDownloadedSnapshot();
    clearAndRefresh();
    // currentDownload_は既にnull (上記応答破棄後に設定済み)

    // 開いているダイアログがまだあればその場で更新する
    if (zenzaiModelDialog_) {
        // 各行を今回ダウンロードした量子化に束縛し直して選択する
        // [OK]ボタン押下でダウンロード直後のものが確実に有効化されるようにする
        const auto rows = zenzaiModelDialog_->findChildren<ZenzaiFamilyRow*>();
        for (ZenzaiFamilyRow* row : rows) {
            bool rebound = false;
            for (int v = 0; v < row->family().variants.size(); ++v) {
                if (row->family().variants[v].key != downloadedKey) {
                    continue;
                }

                row->setVariantIndex(v);
                rebound = true;
                break;
            }

            if (!rebound) {
                continue;
            }
            // 先に更新してラジオを有効化・再ラベル化してからチェックする
            // refreshStateはチェック状態自体を変えない
            refreshZenzaiDialogButtonStates();
            row->radioButton()->setChecked(true);
        }

        // 全ボタンの状態(Download/Delete/OK/Cancel)をディスク状態から更新する
        // currentDownload_はnullptrのため、更新処理は適切なボタンを有効化する
        refreshZenzaiDialogButtonStates();

        // Minor 2: ダイアログが存続中は状況に応じた完了メッセージを表示する
        QMessageBox::information(zenzaiDialogParent(), tr("Download Complete"), tr("The downloaded model is now selected. Click OK to activate it."));
    }
    else {
        // Minor 2: ダイアログは既に閉じられている
        QMessageBox::information(
            this, tr("Download Complete"),
            tr("Neural conversion model has been downloaded successfully.\n"
               "Open \"Manage neural conversion models\" to activate it."));
    }
}

void MainWindow::onDownloadError(QNetworkReply::NetworkError error) {
    // ガード: 古い応答からのシグナルを無視する
    if (qobject_cast<QNetworkReply*>(sender()) != currentDownload_) return;

    // 先に進捗ダイアログを閉じる
    if (downloadProgressDialog_) {
        downloadProgressDialog_->deleteLater();
        downloadProgressDialog_ = nullptr;
    }

    if (!currentDownload_) return;

    QString errorString = currentDownload_->errorString();
    currentDownload_->deleteLater();
    currentDownload_ = nullptr;

    // 書出し失敗で中断した場合は取消扱いにせず保存エラーとして報告する
    const QString fileError = downloadFileError_;
    const QString retryKey = currentDownloadKey_;
    discardPartialDownload();

    // ダウンロード単位の選択状態を消去する
    currentDownloadUrl_.clear();
    currentDownloadExpectedSha256_.clear();
    currentDownloadExpectedBytes_ = 0;
    currentDownloadKey_.clear();
    zenzaiDownloadPending_ = false;

    // ダイアログのボタン状態を戻す (currentDownload_は既にnullptr)
    refreshZenzaiDialogButtonStates();

    if (!fileError.isEmpty()) {
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"),
                              tr("Failed to save model file: %1").arg(fileError));
        return;
    }

    // 停滞中断は再試行を選択できる (保存済みキーで取得をやり直す)
    if (error == QNetworkReply::TimeoutError) {
        QMessageBox::StandardButton reply = QMessageBox::question(
            zenzaiDialogParent(), tr("Download Error"),
            tr("The download stalled and timed out.\n"
               "Do you want to retry the download?\n"
               "Details: %1").arg(errorString),
            QMessageBox::Retry | QMessageBox::Cancel);
        if (reply == QMessageBox::Retry && !retryKey.isEmpty()) {
            beginZenzaiModelDownload(retryKey);
        }
        return;
    }

    // ユーザがキャンセルした場合はエラーを表示しない
    if (error != QNetworkReply::OperationCanceledError) {
        QMessageBox::critical(zenzaiDialogParent(), tr("Download Error"),
                              tr("Failed to download neural conversion model: %1").arg(errorString));
    }
}

void MainWindow::onResetConfiguration() {
    QMessageBox::StandardButton reply = QMessageBox::question(this, tr("Reset Configuration"),
                                                              tr("Resetting will discard any unsaved changes. Continue?"),
                                                              QMessageBox::Yes | QMessageBox::No);

    if (reply == QMessageBox::No) {
        return;
    }

    // 接続競合を避けるため永続セッションを使用する
    // セッションの開始から終了までを1つの作業スレッド呼び出しにまとめる
    struct DefaultProfileFetch {
        bool connected = false;
        std::optional<hazkey::config::CurrentConfig> config;
    };
    const auto call = runServerCallAsync(
        this, tr("Loading default configuration..."), [this]() {
            DefaultProfileFetch fetch;
            fetch.connected = server_.beginSession();
            if (!fetch.connected) {
                return fetch;
            }
            // 既定設定はApplyかOKで保存するまでプレビュー扱いである
            // endSession()は、取得中に例外が出ても必ず実行する
            try {
                fetch.config = server_.getDefaultProfileInSession();
            } catch (...) {
                server_.endSession();
                throw;
            }
            server_.endSession();
            return fetch;
        });
    if (call.aborted()) {
        return;
    }
    if (!call.completed()) {
        QMessageBox::critical(this, tr("Connection Error"),
                              tr("Failed to connect to server."));
        return;
    }
    if (!call.value->connected) {
        QMessageBox::critical(this, tr("Connection Error"),
                              tr("Failed to connect to server."));
        return;
    }
    const auto& configOpt = call.value->config;

    if (!configOpt.has_value()) {
        QMessageBox::critical(this, tr("Configuration Error"), tr("Failed to load default configuration from server."));
        return;
    }

    if (configOpt->profiles_size() != 1) {
        QMessageBox::critical(this, tr("Configuration Error"), tr("The default configuration must contain exactly one profile."));
        return;
    }

    // 現在設定のランタイムメタ情報を引き継ぐ
    // 既定プロファイル応答はプレビュー用のプロファイルのみをあえて含む
    *currentConfig_.mutable_profiles() = configOpt->profiles();
    currentProfile_ = currentConfig_.mutable_profiles(0);
    if (!currentProfile_) {
        QMessageBox::critical(this, tr("Configuration Error"),
                              tr("Failed to access profile."));
        return;
    }

    // 全UI部品を再読込する (設定は取得済みのため取得を省く)
    if (!loadCurrentConfig(false)) {
        QMessageBox::critical(this, tr("Configuration Error"),
                              tr("Failed to update UI."));
        return;
    }

    QTimer::singleShot(0, this, [this]() {
        QMessageBox::information(this, tr("Reset Complete"), tr("Configuration has been reset to defaults. Apply or OK to save."));
    });
}

QWidget* MainWindow::createWarningWidget(const QString& message,
                                         BannerKind kind,
                                         const QString& buttonText,
                                         std::function<void()> buttonCallback) {
    // 背景と文字色はテーマに任せ、左端の線と薄い色味だけで種類を示す
    // スタイルはバナー自身だけに当て、子のラベルとボタンはテーマ本来の描画にする
    // 線と色味は飾りで、本文とボタンの読みやすさはテーマの色で保つ
    const QColor accent = kind == BannerKind::Info ? QColor(0x29, 0x80, 0xb9) : QColor(0xd3, 0x54, 0x00);
    QFrame* warningWidget = new QFrame();
    warningWidget->setObjectName(kWarningBannerObjectName);
    warningWidget->setStyleSheet(QStringLiteral("QFrame#%1 { border-left: 4px solid %2; "
                                                "background-color: rgba(%3, %4, %5, 0.12); }")
                                     .arg(kWarningBannerObjectName, accent.name())
                                     .arg(accent.red())
                                     .arg(accent.green())
                                     .arg(accent.blue()));
    QHBoxLayout* warningLayout = new QHBoxLayout(warningWidget);
    warningLayout->setContentsMargins(10, 6, 6, 6);

    QLabel* warningLabel = new QLabel(message);
    warningLabel->setWordWrap(true);
    warningLayout->addWidget(warningLabel);

    if (!buttonText.isEmpty() && buttonCallback) {
        QPushButton* button = new QPushButton(buttonText);
        connect(button, &QPushButton::clicked, this, buttonCallback);
        warningLayout->addWidget(button);
    }

    return warningWidget;
}

QString MainWindow::userDictFilePath() {
    QString xdg = qEnvironmentVariable("XDG_CONFIG_HOME");
    QString base;
    // XDG Base Directory仕様に従い、絶対パスでない値は無効として既定位置を使う (サーバと同じ規則)
    if (xdg.startsWith(QLatin1Char('/'))) {
        base = xdg + "/hazkey-community";
    }
    else {
        base = QDir::homePath() + "/.config/hazkey-community";
    }

    // GUIが先に作る場合も、umaskに依らず所有者のみアクセス可能な0700で作成する
    QDir().mkpath(QFileInfo(base).absolutePath());
    const QByteArray encodedBase = QFile::encodeName(base);
    if (::mkdir(encodedBase.constData(), S_IRWXU) != 0 && errno != EEXIST) {
        qWarning() << "Failed to create config directory:" << base;
    }

    return base + "/user_dictionary.tsv";
}

void MainWindow::setupUserDict() {
    ui_->userDictTable->setColumnCount(5);
    ui_->userDictTable->setHorizontalHeaderLabels({tr("Reading"), tr("Word"), tr("Comment"), tr("品詞"), tr("Exact match")});
    ui_->userDictTable->horizontalHeader()->setStretchLastSection(false);
    ui_->userDictTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    ui_->userDictTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    ui_->userDictTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    ui_->userDictTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    ui_->userDictTable->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    ui_->userDictTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    ui_->userDictTable->setSelectionMode(QAbstractItemView::SingleSelection);
    ui_->userDictTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    ui_->userDictTable->verticalHeader()->setVisible(false);

    loadUserDictFromDisk();
    refreshUserDictTable();
}

void MainWindow::loadUserDictFromDisk() {
    userDictEntries_.clear();
    QFile file(userDictFilePath());

    if (!file.exists()) return;
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return;

    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf8);
    while (!in.atEnd()) {
        // 単独の'\r'もサーバと同じく行区切りとして扱う ([splitUserDictionaryRecords])
        const QStringList records = splitUserDictionaryRecords(in.readLine());
        for (const QString& line : records) {
            if (line.startsWith('#')) continue;

            if (const auto e = parseUserDictRecord(line)) {
                userDictEntries_.append(*e);
            }
        }
    }
}

bool MainWindow::saveUserDictToDisk() {
    const QString path = userDictFilePath();
    if (!writeUserDictionaryFile(path, userDictEntries_)) {
        QMessageBox::warning(this, tr("User Dictionary"), tr("Failed to save user dictionary to %1").arg(path));
        return false;
    }

    return true;
}

void MainWindow::refreshUserDictTable() {
    ui_->userDictTable->setRowCount(userDictEntries_.size());
    for (int i = 0; i < userDictEntries_.size(); ++i) {
        ui_->userDictTable->setItem(i, 0, new QTableWidgetItem(userDictEntries_[i].reading));
        ui_->userDictTable->setItem(i, 1, new QTableWidgetItem(userDictEntries_[i].word));
        ui_->userDictTable->setItem(i, 2, new QTableWidgetItem(userDictEntries_[i].comment));
        ui_->userDictTable->setItem(i, 3, new QTableWidgetItem(posToDisplay(userDictEntries_[i].pos)));
        ui_->userDictTable->setItem(
            i, 4,
            new QTableWidgetItem(userDictEntries_[i].exactMatch ? QStringLiteral("✓") : QString()));
    }
    onUserDictSelectionChanged();
}

void MainWindow::onUserDictSelectionChanged() {
    const bool enabled = ui_->useUserDict->isChecked();
    const bool hasSel = !ui_->userDictTable->selectedItems().isEmpty();
    ui_->userDictDeleteEntry->setEnabled(enabled && hasSel);
}

bool MainWindow::editUserDictEntryDialog(UserDictEntry& entry, const QString& title) {
    QDialog dialog(this);
    dialog.setWindowTitle(title);
    dialog.setMinimumSize(520, 200);
    auto* form = new QFormLayout();
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    auto* readingEdit = new QLineEdit(entry.reading, &dialog);
    auto* wordEdit = new QLineEdit(entry.word, &dialog);
    auto* commentEdit = new QLineEdit(entry.comment, &dialog);
    auto* posCombo = new QComboBox(&dialog);
    posCombo->addItem(posToDisplay(QStringLiteral("noun")), QStringLiteral("noun"));
    posCombo->addItem(posToDisplay(QStringLiteral("person")), QStringLiteral("person"));
    posCombo->addItem(posToDisplay(QStringLiteral("place")), QStringLiteral("place"));
    posCombo->addItem(posToDisplay(QStringLiteral("verb")), QStringLiteral("verb"));
    int posIndex = posCombo->findData(entry.pos.isEmpty() ? QStringLiteral("noun") : entry.pos);
    posCombo->setCurrentIndex(posIndex >= 0 ? posIndex : 0);
    posCombo->setItemData(3, tr("動詞: 読みの末尾から活用形を自動生成します"), Qt::ToolTipRole);
    form->addRow(tr("Reading (hiragana)"), readingEdit);
    form->addRow(tr("Word"), wordEdit);
    form->addRow(tr("Comment"), commentEdit);
    form->addRow(tr("Part of Speech"), posCombo);

    // 完全一致は読み全体が一致したときだけ先頭に出す指定で、既定はOFF
    auto* exactCheck = new QCheckBox(tr("Exact match"), &dialog);
    exactCheck->setChecked(entry.exactMatch);
    exactCheck->setToolTip(
        tr("Show this word first only when the whole reading matches.\n"
           "It is not shown for a longer reading or for predictions."));
    form->addRow(QString(), exactCheck);

    // 活用情報ラベルは、品詞が[動詞]選択時のみ表示する (意図的に汎用文言にしている)
    // これは、かな末尾判定ロジック (hazkey-server/Sources/hazkey-server/VerbConjugator.swiftにある) の重複を避けるため
    auto* conjugationInfoLabel = new QLabel(&dialog);
    conjugationInfoLabel->setWordWrap(true);
    // 補足文はテーマの淡色の文字色で表示する
    conjugationInfoLabel->setForegroundRole(QPalette::PlaceholderText);
    conjugationInfoLabel->setStyleSheet(QStringLiteral("font-size: small;"));
    conjugationInfoLabel->setVisible(false);
    form->addRow(QString(), conjugationInfoLabel);
    auto updateConjugationInfo = [conjugationInfoLabel, posCombo, exactCheck]() {
        if (posCombo->currentData().toString() == QStringLiteral("verb")) {
            // 完全一致の動詞は活用形を作らないため、説明を差し替える
            conjugationInfoLabel->setText(
                exactCheck->isChecked()
                    ? QCoreApplication::translate("MainWindow",
                          "完全一致では活用形を作りません")
                    : QCoreApplication::translate("MainWindow",
                          "活用形を自動生成します（読みの末尾から判定）"));
            conjugationInfoLabel->setVisible(true);
        } else {
            conjugationInfoLabel->setVisible(false);
        }
    };
    updateConjugationInfo();
    connect(posCombo, &QComboBox::currentIndexChanged, posCombo,
            updateConjugationInfo);
    connect(exactCheck, &QCheckBox::toggled, exactCheck, updateConjugationInfo);

    auto* buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    auto* layout = new QVBoxLayout(&dialog);
    layout->addLayout(form);
    layout->addStretch();
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) return false;
    const QString reading = readingEdit->text().trimmed();
    const QString word = wordEdit->text();
    if (reading.isEmpty() || word.isEmpty()) {
        QMessageBox::warning(this, tr("User Dictionary"),
                             tr("Reading and Word must not be empty."));
        return false;
    }
    const QString comment = commentEdit->text();
    // タブ・LF・CRはTSVの列や行をずらすため、読み・表記・コメントのいずれにも許さない
    // サーバは単独のCRも行区切りとして扱うので、CRも検査する ([isValidUserDictEntry] と同じ規則)
    if (reading.contains('\t') || word.contains('\t') ||
        comment.contains('\t') || reading.contains('\n') ||
        word.contains('\n') || comment.contains('\n') ||
        reading.contains('\r') || word.contains('\r') ||
        comment.contains('\r')) {
        QMessageBox::warning(this, tr("User Dictionary"),
                             tr("Tab and newline characters are not allowed."));
        return false;
    }
    entry.reading = reading;
    entry.word = word;
    entry.comment = comment;
    entry.pos = posCombo->currentData().toString();
    entry.exactMatch = exactCheck->isChecked();
    return true;
}

void MainWindow::onUserDictAdd() {
    UserDictEntry e;
    if (!editUserDictEntryDialog(e, tr("Add Word"))) return;
    userDictEntries_.append(e);
    if (!saveUserDictToDisk()) {
        userDictEntries_.removeLast();
        return;
    }
    refreshUserDictTable();
}

void MainWindow::onUserDictEdit() {
    const int row = ui_->userDictTable->currentRow();
    if (row < 0 || row >= userDictEntries_.size()) return;
    UserDictEntry e = userDictEntries_[row];
    if (!editUserDictEntryDialog(e, tr("Edit Word"))) return;
    const UserDictEntry old = userDictEntries_[row];
    userDictEntries_[row] = e;
    if (!saveUserDictToDisk()) {
        userDictEntries_[row] = old;
        return;
    }
    refreshUserDictTable();
    ui_->userDictTable->selectRow(row);
}

void MainWindow::onUserDictDelete() {
    const int row = ui_->userDictTable->currentRow();
    if (row < 0 || row >= userDictEntries_.size()) return;
    if (QMessageBox::question(this, tr("User Dictionary"),
                              tr("Delete \"%1\" → \"%2\"?").arg(userDictEntries_[row].reading, userDictEntries_[row].word)) != QMessageBox::Yes) {
        return;
    }

    const UserDictEntry removed = userDictEntries_[row];

    userDictEntries_.removeAt(row);
    if (!saveUserDictToDisk()) {
        userDictEntries_.insert(row, removed);
        return;
    }
    refreshUserDictTable();
}

void MainWindow::onUserDictImport() {
    const QString path = QFileDialog::getOpenFileName(this, tr("Import User Dictionary"), QString(),
                                                      tr("Tab-separated files (*.tsv *.txt);;All files (*)"));

    if (path.isEmpty()) return;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::warning(this, tr("User Dictionary"), tr("Failed to open user dictionary file: %1").arg(path));
        return;
    }

    QVector<UserDictEntry> importedEntries;
    int skippedRows = 0;
    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf8);
    while (!in.atEnd()) {
        // 単独の'\r'もサーバと同じく行区切りとして扱う ([splitUserDictionaryRecords])
        const QStringList records = splitUserDictionaryRecords(in.readLine());
        for (const QString& line : records) {
            if (line.startsWith('#')) continue;

            if (const auto entry = parseUserDictRecord(line)) {
                importedEntries.append(*entry);
            } else {
                ++skippedRows;
            }
        }
    }

    if (importedEntries.isEmpty()) {
        QMessageBox::information(this, tr("User Dictionary"), tr("No valid user dictionary entries were found."));
        return;
    }

    const QVector<UserDictEntry> backup = userDictEntries_;
    int updatedEntries = 0;
    int addedEntries = 0;
    for (const auto& imported : importedEntries) {
        bool updated = false;
        for (auto& existing : userDictEntries_) {
            if (existing.reading == imported.reading &&
                existing.word == imported.word) {
                existing = imported;
                updated = true;
                break;
            }
        }

        if (updated) {
            ++updatedEntries;
        }
        else {
            userDictEntries_.append(imported);
            ++addedEntries;
        }
    }

    if (!saveUserDictToDisk()) {
        userDictEntries_ = backup;
        return;
    }

    refreshUserDictTable();
    QMessageBox::information(this, tr("User Dictionary"),
                             tr("Imported %1 new and updated %2 entries; skipped %3 malformed rows.")
                                 .arg(addedEntries)
                                 .arg(updatedEntries)
                                 .arg(skippedRows));
}

void MainWindow::onUserDictExport() {
    const QString path = QFileDialog::getSaveFileName(this, tr("Export User Dictionary"), QString(),
                                                      tr("Tab-separated files (*.tsv *.txt);;All files (*)"));

    if (path.isEmpty()) return;

    if (!writeUserDictionaryFile(path, userDictEntries_)) {
        QMessageBox::warning(this, tr("User Dictionary"), tr("Failed to export user dictionary to %1").arg(path));
        return;
    }

    QMessageBox::information(this, tr("User Dictionary"), tr("Exported user dictionary to %1").arg(path));
}
