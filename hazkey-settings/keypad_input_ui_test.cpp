/**
 * @file keypad_input_ui_test.cpp
 * @brief テンキー入力設定のenum値と2つのウィジェットの対応を検証するテスト
 */
#include <QCheckBox>
#include <QComboBox>
#include <QtTest/QtTest>

#include "config_definitions.h"

namespace {

/** @brief テストで使うprotobuf列挙型の別名 */
using Mode = hazkey::config::Profile_KeypadInputMode;

/** @brief 素通りを表すprotobuf列挙値 */
constexpr Mode kPassthrough =
    hazkey::config::Profile_KeypadInputMode_KEYPAD_INPUT_PASSTHROUGH;
/** @brief 半角を表すprotobuf列挙値 */
constexpr Mode kHalfwidth =
    hazkey::config::Profile_KeypadInputMode_KEYPAD_INPUT_HALFWIDTH;
/** @brief 全角を表すprotobuf列挙値 */
constexpr Mode kFullwidth =
    hazkey::config::Profile_KeypadInputMode_KEYPAD_INPUT_FULLWIDTH;
/** @brief 未設定を表すprotobuf列挙値 */
constexpr Mode kUnspecified =
    hazkey::config::Profile_KeypadInputMode_KEYPAD_INPUT_MODE_UNSPECIFIED;

}  // namespace

/**
 * @class KeypadInputUiTest
 * @brief ConfigDefs::KeypadInputModeと[ユーザインターフェース]タブのテンキー設定を検証する
 */
class KeypadInputUiTest : public QObject {
    Q_OBJECT

   private slots:
    /** @brief 有効な値と未設定・未知の値について、期待するウィジェット状態と読み戻し値を用意する */
    void mapsModeToWidgets_data();
    /** @brief enum値を2つのウィジェットへ設定し、表示状態と読み戻し値を検証する */
    void mapsModeToWidgets();
};

void KeypadInputUiTest::mapsModeToWidgets_data() {
    QTest::addColumn<int>("mode");
    QTest::addColumn<bool>("expectedChecked");
    QTest::addColumn<int>("expectedIndex");
    QTest::addColumn<int>("expectedMode");
    QTest::newRow("passthrough")
        << static_cast<int>(kPassthrough) << true
        << ConfigDefs::KeypadInputMode::HALFWIDTH_INDEX
        << static_cast<int>(kPassthrough);
    QTest::newRow("halfwidth")
        << static_cast<int>(kHalfwidth) << false
        << ConfigDefs::KeypadInputMode::HALFWIDTH_INDEX
        << static_cast<int>(kHalfwidth);
    QTest::newRow("fullwidth")
        << static_cast<int>(kFullwidth) << false
        << ConfigDefs::KeypadInputMode::FULLWIDTH_INDEX
        << static_cast<int>(kFullwidth);
    // 未設定と未知の値は素通りとして表示する
    QTest::newRow("unspecified")
        << static_cast<int>(kUnspecified) << true
        << ConfigDefs::KeypadInputMode::DEFAULT_WIDTH_INDEX
        << static_cast<int>(kPassthrough);
    QTest::newRow("unknown positive")
        << 99 << true << ConfigDefs::KeypadInputMode::DEFAULT_WIDTH_INDEX
        << static_cast<int>(kPassthrough);
}

void KeypadInputUiTest::mapsModeToWidgets() {
    QFETCH(int, mode);
    QFETCH(bool, expectedChecked);
    QFETCH(int, expectedIndex);
    QFETCH(int, expectedMode);

    QCheckBox passthrough;
    QComboBox width;
    width.addItems({QStringLiteral("Half-width"), QStringLiteral("Full-width")});
    // 前の状態が残っても結果が変わらないことを確かめるため、逆の状態から始める
    passthrough.setChecked(!expectedChecked);
    width.setCurrentIndex(1 - expectedIndex);

    ConfigDefs::KeypadInputMode::setToUi(&passthrough, &width, mode);
    QCOMPARE(passthrough.isChecked(), expectedChecked);
    QCOMPARE(width.currentIndex(), expectedIndex);
    QCOMPARE(static_cast<int>(
                 ConfigDefs::KeypadInputMode::getFromUi(&passthrough, &width)),
             expectedMode);
}

QTEST_MAIN(KeypadInputUiTest)
#include "keypad_input_ui_test.moc"
