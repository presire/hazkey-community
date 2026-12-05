/**
 * @file keysequence_util_test.cpp
 * @brief keysequence_util.hのQtテスト
 *
 * QKeySequence ⇔ fcitx5 Key文字列の相互変換が、[Ctrl]/[Control] および [Meta]/[Super] の表記マッピングを含めて正しく行われることを検証する
 * テストは、Qt Testフレームワーク (QTEST_MAIN) で実行される
 */

#include <QtTest/QtTest>

#include "keysequence_util.h"

/**
 * @brief keysequence_utilの変換APIを検証するテストクラス
 *
 * データ駆動の双方向変換テストだけを持ち、空入力・修飾キーなし単一キー・[無変換]キーもデータ行として扱う
 */
class KeySequenceUtilTest : public QObject {
    Q_OBJECT

   private slots:
    void testQtToFcitxRoundTrip_data();
    void testQtToFcitxRoundTrip();
};

/**
 * @brief testQtToFcitxRoundTripのデータプロバイダ
 *
 * 各データ行は、Qt表記 (qtString) と期待されるfcitx5表記 (fcitxString) のペアを保持する
 * [Ctrl]/[Control]、[Meta]/[Super] のマッピング、変更不要なトークン、修飾キーなしの単一キー、空入力を網羅する
 */
void KeySequenceUtilTest::testQtToFcitxRoundTrip_data() {
    QTest::addColumn<QString>("qtString");
    QTest::addColumn<QString>("fcitxString");

    QTest::newRow("ctrl shift l") << QStringLiteral("Ctrl+Shift+L")
                                  << QStringLiteral("Control+Shift+L");
    QTest::newRow("ctrl l") << QStringLiteral("Ctrl+L")
                            << QStringLiteral("Control+L");
    QTest::newRow("alt shift x unchanged")
        << QStringLiteral("Alt+Shift+X") << QStringLiteral("Alt+Shift+X");
    QTest::newRow("meta k") << QStringLiteral("Meta+K")
                            << QStringLiteral("Super+K");
    QTest::newRow("ctrl alt z") << QStringLiteral("Ctrl+Alt+Z")
                                << QStringLiteral("Control+Alt+Z");
    QTest::newRow("f5 single key") << QStringLiteral("F5")
                                     << QStringLiteral("F5");
    QTest::newRow("muhenkan single key") << QStringLiteral("Muhenkan")
                                         << QStringLiteral("Muhenkan");
    QTest::newRow("l single key") << QStringLiteral("L") << QStringLiteral("L");
    QTest::newRow("empty") << QString() << QString();
}

/**
 * @brief Qt表記とfcitx5表記の双方向変換を検証する
 *
 * データプロバイダ (testQtToFcitxRoundTrip_data) の各行について、Qt → fcitx5 の変換結果が期待値と一致し、
 * fcitx5 → Qt の変換結果をPortableTextで文字列化したものが元のQt表記と一致することを確認する
 * 空文字列は双方向とも空のまま扱われる
 */
void KeySequenceUtilTest::testQtToFcitxRoundTrip() {
    QFETCH(QString, qtString);
    QFETCH(QString, fcitxString);

    // Qt -> fcitx5
    QCOMPARE(fcitxKeyStringFromQKeySequence(
                 QKeySequence::fromString(qtString, QKeySequence::PortableText)),
             fcitxString);
    // fcitx5 -> Qt
    QCOMPARE(qKeySequenceFromFcitxKeyString(fcitxString)
                 .toString(QKeySequence::PortableText),
             qtString);
}

QTEST_MAIN(KeySequenceUtilTest)
#include "keysequence_util_test.moc"
