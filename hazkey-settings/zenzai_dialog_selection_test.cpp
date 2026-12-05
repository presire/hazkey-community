/**
 * @file zenzai_dialog_selection_test.cpp
 * @brief モデル削除後の量子化バリアント選択の再決定を検証するテスト
 */

#include <QtTest/QtTest>

#include "zenzai_dialog_selection.h"

namespace {

/**
 * @brief テスト用のモデル系列を組み立てる
 * @param familyKey 系列キー
 * @param variantKeys 系列に属するバリアントのモデルキー
 * @return ダウンロード状態を持たない系列
 */
ZenzaiModelFamily makeFamily(const QString& familyKey, const QStringList& variantKeys) {
    ZenzaiModelFamily family;
    family.familyKey = familyKey;
    for (const QString& key : variantKeys) {
        ZenzaiModelOption option;
        option.key = key;
        family.variants.append(option);
    }
    return family;
}

/**
 * @brief 決定テーブルの全行で共有するモデル系列
 * @return 単一バリアント系列と3バリアント系列の組
 */
QVector<ZenzaiModelFamily> sharedFamilies() {
    return {
        makeFamily(QStringLiteral("single"), {QStringLiteral("single-model")}),
        makeFamily(QStringLiteral("multi"), {QStringLiteral("multi-f16"),
                                             QStringLiteral("multi-q4"),
                                             QStringLiteral("multi-q5")}),
    };
}

}  // namespace

/**
 * @brief モデル削除後のチェック選択解決の回帰ガード
 */
class ZenzaiDialogSelectionTest : public QObject {
    Q_OBJECT

   private slots:
    /** @brief 削除後の選択再決定の入力と期待値を用意する */
    void reconcileSelection_data();
    /** @brief 削除された系列・バリアントに応じた選択の再決定を検証する */
    void reconcileSelection();
    /** @brief 削除されたモデルが無関係なら選択を維持する */
    void preservesSelectionWhenDeletedModelWasUnrelated();
    /** @brief アクティブなモデルが削除されても選択中の既存バリアントを維持する */
    void preservesCheckedSelectionWhenActiveModelIsDeleted();
    /** @brief アクティブなモデルが削除され選択が無ければカタログ順の既存モデルを選ぶ */
    void selectsCatalogModelWhenActiveModelIsDeletedWithoutCheckedSelection();
    /** @brief 既存のダウンロード済みモデルを指す選択だけが有効化できることを検証する */
    void activatesOnlyExistingDownloadedSelection();
};

void ZenzaiDialogSelectionTest::reconcileSelection_data() {
    QTest::addColumn<QStringList>("downloadedKeys");
    QTest::addColumn<QString>("activeKey");
    QTest::addColumn<bool>("hasSelection");
    QTest::addColumn<int>("selectionFamily");
    QTest::addColumn<int>("selectionVariant");
    QTest::addColumn<QString>("deletedKey");
    QTest::addColumn<bool>("expectedHasSelection");
    QTest::addColumn<int>("expectedFamily");
    QTest::addColumn<int>("expectedVariant");

    QTest::newRow("same family replacement variant")
        << QStringList{QStringLiteral("single-model"), QStringLiteral("multi-q4")}
        << QStringLiteral("multi-q5") << true << 1 << 2
        << QStringLiteral("multi-q5") << true << 1 << 1;
    QTest::newRow("catalog order fallback")
        << QStringList{QStringLiteral("single-model")}
        << QStringLiteral("multi-q4") << true << 1 << 1
        << QStringLiteral("multi-q4") << true << 0 << 0;
    QTest::newRow("no downloaded models remain") << QStringList{}
        << QStringLiteral("single-model") << true << 0 << 0
        << QStringLiteral("single-model") << false << 0 << 0;
}

void ZenzaiDialogSelectionTest::reconcileSelection() {
    QFETCH(QStringList, downloadedKeys);
    QFETCH(QString, activeKey);
    QFETCH(bool, hasSelection);
    QFETCH(int, selectionFamily);
    QFETCH(int, selectionVariant);
    QFETCH(QString, deletedKey);
    QFETCH(bool, expectedHasSelection);
    QFETCH(int, expectedFamily);
    QFETCH(int, expectedVariant);

    const QVector<ZenzaiModelFamily> families = sharedFamilies();
    const QSet<QString> downloaded(downloadedKeys.begin(), downloadedKeys.end());
    const std::optional<ZenzaiDialogSelection> selection =
        hasSelection ? std::optional<ZenzaiDialogSelection>(
                           ZenzaiDialogSelection{selectionFamily, selectionVariant})
                     : std::nullopt;

    const auto reconciled = reconcileZenzaiDialogSelection(
        families, downloaded, deletedKey, selection, activeKey);

    QCOMPARE(reconciled.has_value(), expectedHasSelection);
    if (expectedHasSelection) {
        QCOMPARE(reconciled->familyIndex, expectedFamily);
        QCOMPARE(reconciled->variantIndex, expectedVariant);
    }
}

void ZenzaiDialogSelectionTest::preservesSelectionWhenDeletedModelWasUnrelated() {
    const QVector<ZenzaiModelFamily> families = sharedFamilies();
    const QSet<QString> downloadedKeys = {QStringLiteral("single-model"),
                                          QStringLiteral("multi-q4")};

    const auto selection = reconcileZenzaiDialogSelection(
        families, downloadedKeys, QStringLiteral("multi-q4"),
        ZenzaiDialogSelection{0, 0}, QString());

    QVERIFY(selection.has_value());
    QCOMPARE(selection->familyIndex, 0);
    QCOMPARE(selection->variantIndex, 0);
}

void ZenzaiDialogSelectionTest::preservesCheckedSelectionWhenActiveModelIsDeleted() {
    const QVector<ZenzaiModelFamily> families = sharedFamilies();
    // 削除直後のダウンロード済み集合には、消えた有効化モデルは含まれない
    const QSet<QString> downloadedKeys = {QStringLiteral("multi-q4")};

    const auto selection = reconcileZenzaiDialogSelection(
        families, downloadedKeys, QStringLiteral("single-model"),
        ZenzaiDialogSelection{1, 1}, QStringLiteral("single-model"));

    QVERIFY(selection.has_value());
    QCOMPARE(selection->familyIndex, 1);
    QCOMPARE(selection->variantIndex, 1);
}

void ZenzaiDialogSelectionTest::selectsCatalogModelWhenActiveModelIsDeletedWithoutCheckedSelection() {
    const QVector<ZenzaiModelFamily> families = sharedFamilies();
    const QSet<QString> downloadedKeys = {QStringLiteral("multi-q4")};

    const auto selection = reconcileZenzaiDialogSelection(
        families, downloadedKeys, QStringLiteral("single-model"), std::nullopt,
        QStringLiteral("single-model"));

    QVERIFY(selection.has_value());
    QCOMPARE(selection->familyIndex, 1);
    QCOMPARE(selection->variantIndex, 1);
}

void ZenzaiDialogSelectionTest::activatesOnlyExistingDownloadedSelection() {
    const QVector<ZenzaiModelFamily> families = sharedFamilies();
    const QSet<QString> downloadedKeys = {QStringLiteral("single-model"),
                                          QStringLiteral("multi-q4")};

    QVERIFY(isZenzaiSelectionActivatable(families, downloadedKeys, ZenzaiDialogSelection{0, 0}));
    QVERIFY(isZenzaiSelectionActivatable(families, downloadedKeys, ZenzaiDialogSelection{1, 1}));
    QVERIFY(!isZenzaiSelectionActivatable(families, downloadedKeys, ZenzaiDialogSelection{1, 0}));
    QVERIFY(!isZenzaiSelectionActivatable(families, downloadedKeys, ZenzaiDialogSelection{1, 2}));
    QVERIFY(!isZenzaiSelectionActivatable(families, downloadedKeys, std::nullopt));
}

QTEST_MAIN(ZenzaiDialogSelectionTest)

#include "zenzai_dialog_selection_test.moc"
