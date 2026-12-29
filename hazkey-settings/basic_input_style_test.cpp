/**
 * @file basic_input_style_test.cpp
 * @brief basic_input_styleの純ロジックテスト (MainWindow / ソケット非依存)
 */
#include <QtTest/QtTest>

#include "basic_input_style.h"

using namespace BasicInputStyleKeymaps;
using namespace BasicInputStyleTables;

/**
 * @brief テスト用のファイル内ヘルパー
 */
namespace {

/**
 * @brief テスト用の完全な利用可能一覧 (レガシー + 新分割 + テーブル) を作る
 * @return 利用可能キーマップのエントリ列
 */
QVector<BasicAvailableEntry> fullAvailableKeymaps()
{
    const QStringList names = {
        fullwidthPeriod, fullwidthComma, fullwidthNumber, fullwidthSpace,
        japaneseSymbol, legacyFullwidthSymbol,
        fullwidthBasicSymbol, fullwidthQuotation, typographicQuotation,
        japaneseBracket, fullwidthBracket, halfwidthBracket, jisKana,
        jisKanaFullwidthPeriod, jisKanaFullwidthComma};
    QVector<BasicAvailableEntry> entries;
    for (const QString& name : names) {
        entries.append({name, true, QStringLiteral("builtin/") + name + QStringLiteral(".keymap")});
    }
    return entries;
}

/**
 * @brief テスト用の完全な入力テーブル一覧を作る
 * @return 利用可能入力テーブルのエントリ列
 */
QVector<BasicAvailableEntry> fullAvailableTables()
{
    return {{romaji, true, QStringLiteral("builtin/Romaji.table")},
            {kana, true, QStringLiteral("builtin/Kana.table")}};
}

/**
 * @brief 名前だけの有効キーマップ / 入力テーブル一覧を作る (投影テスト用)
 * @param names エントリ化する名前の一覧
 * @return 名前と組込フラグだけを持つエントリ列
 */
QVector<BasicProfileEntry> keymapEntries(const QStringList& names)
{
    QVector<BasicProfileEntry> entries;
    for (const QString& name : names) {
        entries.append({name, true, QString()});
    }
    return entries;
}

/**
 * @brief 有効一覧をBasicへの逆投影にかける (既定でローマ字テーブルとサブモード入口を補う)
 * @param keymapNames 有効キーマップ名 (先頭 = 高優先)
 * @param tableNames 有効入力テーブル名
 * @param submodeEntryPointChars サブモード入口文字
 * @return 逆投影結果
 */
BasicInputStyleProjection project(const QStringList& keymapNames,
                                  const QStringList& tableNames = {romaji},
                                  const QString& submodeEntryPointChars =
                                      QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZ"))
{
    return projectBasicInputStyle(submodeEntryPointChars, keymapEntries(keymapNames),
                                  keymapEntries(tableNames));
}

/**
 * @brief 計画のキーマップ名だけを取り出す
 * @param plan 計画
 * @return 優先順のキーマップ名
 */
QStringList namesOf(const BasicInputStylePlan& plan)
{
    QStringList names;
    for (const BasicProfileEntry& entry : plan.keymaps) {
        names << entry.name;
    }
    return names;
}

/**
 * @brief ローマ字モードのサブモード入口文字
 */
const QString kRomajiSubmode = QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZ");

} // namespace

/**
 * @brief buildBasicInputStylePlan / projectBasicInputStyle の純ロジックテスト
 *
 * MainWindowやソケットに依存せず、計画生成と逆投影だけを検証する
 */
class BasicInputStyleTest : public QObject {
    Q_OBJECT

private slots:
    /** @brief 既定選択・優先順序・代表的な組合せの計画と、その逆投影の往復を検証する */
    void planRespectsPriorityOrder();
    /** @brief 必須キーマップ・入力テーブルの欠落が部分計画なしの全か無かになることを検証する */
    void planMissingKeymapFailsAllOrNothing();
    /** @brief レガシー構成の互換・表示専用・非互換の判定を検証する */
    void projectionLegacyFullwidthSymbolCompatible();
    /** @brief 有効キーマップに組み込みの[JIS Kana]が含まれるかの判定を検証する */
    void jisKanaKeymapDetection();
};

void BasicInputStyleTest::planRespectsPriorityOrder()
{
    // 計画が成立したら、キーマップ名・テーブル・サブモード・サーバ報告値の引き継ぎ・
    // 逆投影の往復 (同一選択値) までを1回で確かめる
    const auto check = [this](const BasicInputStyleSelection& selection,
                              const QStringList& expectedNames) {
        const BasicInputStylePlan plan = buildBasicInputStylePlan(
            selection, fullAvailableKeymaps(), fullAvailableTables());
        QVERIFY(plan.ok);
        QCOMPARE(namesOf(plan), expectedNames);
        QCOMPARE(plan.tables.size(), 1);
        QCOMPARE(plan.tables[0].name, romaji);
        QCOMPARE(plan.submodeEntryPointChars, kRomajiSubmode);
        for (const BasicProfileEntry& entry : plan.keymaps) {
            QVERIFY(entry.name != legacyFullwidthSymbol);
        }
        for (const BasicProfileEntry& entry : plan.keymaps) {
            QCOMPARE(entry.filename, QStringLiteral("builtin/") + entry.name +
                                         QStringLiteral(".keymap"));
            QVERIFY(entry.isBuiltin);
        }

        const BasicInputStyleProjection projection =
            projectBasicInputStyle(plan.submodeEntryPointChars, plan.keymaps, plan.tables);
        QVERIFY(projection.compatible);
        QVERIFY(!projection.legacyDisplayOnly);
        QCOMPARE(projection.selection, selection);
    };

    // 既定は全角数字 / 全角基本記号 / 全角引用符 / 和字括弧 / 全角スペース + 和字記号
    check(BasicInputStyleSelection{},
          {fullwidthNumber, fullwidthBasicSymbol, fullwidthQuotation, japaneseBracket,
           fullwidthSpace, japaneseSymbol});

    // 句読点 → 数字 → 全角基本記号 → 引用符 → 括弧 → 空白 → 和字記号の優先順
    BasicInputStyleSelection full;
    full.punctuationStyle = 1; // Period+Comma
    full.numberStyle = 0;      // 全角
    full.symbolStyle = 0;      // 全角
    full.quotationStyle = 1;   // 組版
    full.bracketStyle = 2;     // 半角括弧
    full.spaceStyle = 0;       // 全角
    check(full,
          {fullwidthPeriod, fullwidthComma, fullwidthNumber, fullwidthBasicSymbol,
           typographicQuotation, halfwidthBracket, fullwidthSpace, japaneseSymbol});

    // 半角側の選択はマップを減らし、和字記号だけは常に最後に残る
    BasicInputStyleSelection halfwidth;
    halfwidth.punctuationStyle = 2; // 句点+カンマ
    halfwidth.numberStyle = 1;      // 半角
    halfwidth.symbolStyle = 1;      // 半角
    halfwidth.quotationStyle = 2;   // 半角
    halfwidth.bracketStyle = 1;     // 全角括弧
    halfwidth.spaceStyle = 1;       // 半角
    check(halfwidth, {fullwidthComma, fullwidthBracket, japaneseSymbol});

    // かなモードは [JIS Kana] と、任意の [Fullwidth Space]・句読点だけを使う
    BasicInputStyleSelection kanaSelection;
    kanaSelection.mainInputStyle = 1;
    kanaSelection.quotationStyle = 1;
    kanaSelection.bracketStyle = 2;
    kanaSelection.spaceStyle = 1;
    const BasicInputStylePlan halfSpace = buildBasicInputStylePlan(
        kanaSelection, fullAvailableKeymaps(), fullAvailableTables());
    QVERIFY(halfSpace.ok);
    QCOMPARE(namesOf(halfSpace), QStringList{jisKana});
    QCOMPARE(halfSpace.tables.size(), 1);
    QCOMPARE(halfSpace.tables[0].name, kana);
    QVERIFY(halfSpace.submodeEntryPointChars.isEmpty());
    const BasicInputStyleProjection kanaProjection =
        projectBasicInputStyle(QString(), halfSpace.keymaps, halfSpace.tables);
    QVERIFY(kanaProjection.compatible);
    QCOMPARE(kanaProjection.selection.mainInputStyle, 1);
    QCOMPARE(kanaProjection.selection.spaceStyle, 1);

    kanaSelection.spaceStyle = 0;
    const BasicInputStylePlan fullSpace = buildBasicInputStylePlan(
        kanaSelection, fullAvailableKeymaps(), fullAvailableTables());
    QVERIFY(fullSpace.ok);
    QCOMPARE(namesOf(fullSpace), (QStringList{fullwidthSpace, jisKana}));
    const BasicInputStyleProjection fullSpaceProjection =
        projectBasicInputStyle(QString(), fullSpace.keymaps, fullSpace.tables);
    QVERIFY(fullSpaceProjection.compatible);
    QCOMPARE(fullSpaceProjection.selection.spaceStyle, 0);

    // 句読点は4通りとも、かなモード用のキーマップへ変換して元の選択へ戻せる
    const QStringList kanaPunctuation[] = {
        {}, {jisKanaFullwidthPeriod, jisKanaFullwidthComma},
        {jisKanaFullwidthComma}, {jisKanaFullwidthPeriod}};
    for (int style = 0; style < 4; ++style) {
        kanaSelection.punctuationStyle = style;
        const BasicInputStylePlan plan = buildBasicInputStylePlan(
            kanaSelection, fullAvailableKeymaps(), fullAvailableTables());
        QVERIFY(plan.ok);
        QCOMPARE(namesOf(plan),
                 QStringList{fullwidthSpace} + kanaPunctuation[style] + QStringList{jisKana});
        const BasicInputStyleProjection projection =
            projectBasicInputStyle(QString(), plan.keymaps, plan.tables);
        QVERIFY(projection.compatible);
        QCOMPARE(projection.selection.punctuationStyle, style);
    }
}

void BasicInputStyleTest::planMissingKeymapFailsAllOrNothing()
{
    const QVector<BasicAvailableEntry> allKeymaps = fullAvailableKeymaps();
    const QVector<BasicAvailableEntry> tables = fullAvailableTables();

    // 指定名を利用可能一覧から除き、必要なら非組込として報告し直す
    const auto availableWithout = [&allKeymaps](const QStringList& removed,
                                                const QStringList& nonBuiltin,
                                                bool empty) {
        if (empty) {
            return QVector<BasicAvailableEntry>{};
        }
        QVector<BasicAvailableEntry> entries;
        for (const BasicAvailableEntry& entry : allKeymaps) {
            if (removed.contains(entry.name)) {
                continue;
            }
            BasicAvailableEntry adjusted = entry;
            if (nonBuiltin.contains(entry.name)) {
                adjusted.isBuiltin = false;
            }
            entries.append(adjusted);
        }
        return entries;
    };

    // 組版引用符が無ければ、その選択は成立せず部分計画も返さない
    const QVector<BasicAvailableEntry> noTypographic =
        availableWithout({typographicQuotation}, {}, false);
    BasicInputStyleSelection quotation;
    quotation.quotationStyle = 1;
    const BasicInputStylePlan missingQuotation =
        buildBasicInputStylePlan(quotation, noTypographic, tables);
    QVERIFY(!missingQuotation.ok);
    QVERIFY(missingQuotation.keymaps.isEmpty());
    QVERIFY(missingQuotation.missingKeymaps.contains(typographicQuotation));

    // そのマップを必要としない選択なら、同じ利用可能一覧でも成立する
    quotation.quotationStyle = 2;
    QVERIFY(buildBasicInputStylePlan(quotation, noTypographic, tables).ok);

    // 半角括弧の欠落も同じ規則で拒否し、必要としない選択は通す
    const QVector<BasicAvailableEntry> noHalfwidthBracket =
        availableWithout({halfwidthBracket}, {}, false);
    BasicInputStyleSelection bracket;
    bracket.bracketStyle = 2;
    QVERIFY(!buildBasicInputStylePlan(bracket, noHalfwidthBracket, tables).ok);
    bracket.bracketStyle = 0;
    QVERIFY(buildBasicInputStylePlan(bracket, noHalfwidthBracket, tables).ok);

    // 入力テーブルが1つも無ければキーマップ計画もテーブル計画も返さない
    const BasicInputStylePlan noTables = buildBasicInputStylePlan(
        BasicInputStyleSelection{}, allKeymaps, {});
    QVERIFY(!noTables.ok);
    QVERIFY(noTables.keymaps.isEmpty());
    QVERIFY(noTables.tables.isEmpty());
    QVERIFY(noTables.missingTables.contains(romaji));

    // 非組込として報告された同名エントリは利用可能と見なさない
    const QVector<BasicAvailableEntry> nonBuiltinBracket =
        availableWithout({}, {japaneseBracket}, false);
    const BasicInputStylePlan notBuiltin = buildBasicInputStylePlan(
        BasicInputStyleSelection{}, nonBuiltinBracket, tables);
    QVERIFY(!notBuiltin.ok);
    QVERIFY(notBuiltin.missingKeymaps.contains(japaneseBracket));
}

void BasicInputStyleTest::projectionLegacyFullwidthSymbolCompatible()
{
    // レガシーの[Fullwidth Symbol]単独構成は互換 (全角基本記号 / 全角引用符 / 和字括弧)
    const BasicInputStyleProjection simple =
        project({legacyFullwidthSymbol, japaneseSymbol});
    QVERIFY(simple.compatible);
    QVERIFY(!simple.legacyDisplayOnly);
    QCOMPARE(simple.selection.symbolStyle, 0);
    QCOMPARE(simple.selection.quotationStyle, 0);
    QCOMPARE(simple.selection.bracketStyle, 0);
    QCOMPARE(simple.selection.numberStyle, 1);
    QCOMPARE(simple.selection.spaceStyle, 1);

    // 句読点・数字・空白を併用したフルのレガシー構成
    const BasicInputStyleProjection full =
        project({fullwidthPeriod, fullwidthComma, fullwidthNumber, legacyFullwidthSymbol,
                 fullwidthSpace, japaneseSymbol});
    QVERIFY(full.compatible);
    QCOMPARE(full.selection.punctuationStyle, 1);
    QCOMPARE(full.selection.numberStyle, 0);
    QCOMPARE(full.selection.symbolStyle, 0);
    QCOMPARE(full.selection.spaceStyle, 0);

    // 旧サーバ既定順 (末尾の Space と和字記号の入れ替わり) も互換
    const BasicInputStyleProjection oldDefault = project(
        {fullwidthNumber, legacyFullwidthSymbol, japaneseSymbol, fullwidthSpace});
    QVERIFY(oldDefault.compatible);
    QVERIFY(!oldDefault.legacyDisplayOnly);
    QCOMPARE(oldDefault.selection, BasicInputStyleSelection{});
    QCOMPARE(project({fullwidthNumber, legacyFullwidthSymbol, fullwidthSpace, japaneseSymbol})
                 .selection,
             oldDefault.selection);

    // 和字記号のみ + 全角スペースの旧順は表示専用投影
    const BasicInputStyleProjection swapped = project({japaneseSymbol, fullwidthSpace});
    QVERIFY(swapped.compatible);
    QVERIFY(swapped.legacyDisplayOnly);
    QCOMPARE(swapped.selection.spaceStyle, 0);

    // レガシーの和字記号のみ構成は半角基本記号 / 半角引用符 / 和字括弧の表示専用投影
    const BasicInputStyleProjection bare = project({japaneseSymbol});
    QVERIFY(bare.compatible);
    QVERIFY(bare.legacyDisplayOnly);
    QCOMPARE(bare.selection.symbolStyle, 1);
    QCOMPARE(bare.selection.quotationStyle, 2);
    QCOMPARE(bare.selection.bracketStyle, 0);
    const BasicInputStyleProjection bareWithComma = project({fullwidthComma, japaneseSymbol});
    QVERIFY(bareWithComma.compatible);
    QVERIFY(bareWithComma.legacyDisplayOnly);
    QCOMPARE(bareWithComma.selection.punctuationStyle, 2);

    // 上書き関係のある順序違反・句読点の末尾・新形式の非正準順は非互換
    QVERIFY(!project({fullwidthNumber, japaneseSymbol, legacyFullwidthSymbol, fullwidthSpace})
                 .compatible);
    QVERIFY(!project({fullwidthNumber, legacyFullwidthSymbol, japaneseSymbol, fullwidthSpace,
                      fullwidthComma})
                 .compatible);
    QVERIFY(!project({fullwidthNumber, fullwidthBasicSymbol, japaneseBracket, japaneseSymbol,
                      fullwidthSpace})
                 .compatible);

    // レガシーと新分割マップの混在、括弧マップの数が0/2、和字記号の先頭・欠落・重複は非互換
    QVERIFY(!project({legacyFullwidthSymbol, japaneseBracket, japaneseSymbol}).compatible);
    QVERIFY(!project({fullwidthBasicSymbol, japaneseSymbol}).compatible);
    QVERIFY(!project({japaneseBracket, halfwidthBracket, japaneseSymbol}).compatible);
    QVERIFY(!project({japaneseSymbol, legacyFullwidthSymbol}).compatible);
    QVERIFY(!project({japaneseSymbol, halfwidthBracket}).compatible);
    QVERIFY(!project({japaneseBracket}).compatible);
    QVERIFY(!project({japaneseSymbol, japaneseSymbol}).compatible);

    // カスタム / 未知のエントリ、テーブル異常、サブモード入口の不一致は非互換
    QVector<BasicProfileEntry> withCustom = keymapEntries({japaneseSymbol});
    withCustom.append({QStringLiteral("My Keymap"), false, QStringLiteral("my.keymap")});
    QVERIFY(!projectBasicInputStyle(kRomajiSubmode, withCustom, keymapEntries({romaji}))
                 .compatible);
    QVector<BasicProfileEntry> customTable = keymapEntries({romaji});
    customTable[0].isBuiltin = false;
    QVERIFY(!projectBasicInputStyle(kRomajiSubmode, keymapEntries({japaneseSymbol}), customTable)
                 .compatible);
    QVERIFY(!project({QStringLiteral("Fancy Symbol"), japaneseSymbol}).compatible);
    QVERIFY(!project({japaneseSymbol}, {romaji, kana}).compatible);
    QVERIFY(!project({japaneseSymbol}, {romaji}, QStringLiteral("ABC")).compatible);
    QVERIFY(!projectBasicInputStyle(kRomajiSubmode, {}, keymapEntries({romaji})).compatible);

    // かなモードは [Fullwidth Space] → [JIS Kana] の順だけを許し、ローマ字サブモード入口や
    // 引用符・括弧マップの混在、JIS Kana の欠落は非互換
    QVERIFY(project({jisKana}, {kana}, QString()).compatible);
    QVERIFY(project({fullwidthSpace, jisKana}, {kana}, QString()).compatible);
    QVERIFY(!project({jisKana, fullwidthSpace}, {kana}, QString()).compatible);
    QVERIFY(!project({japaneseBracket, jisKana}, {kana}, QString()).compatible);
    QVERIFY(!project({fullwidthSpace}, {kana}, QString()).compatible);
    // ローマ字用の句読点は「る」「ね」を打てなくするため、かなモードでは非互換
    QVERIFY(!project({fullwidthPeriod, jisKana}, {kana}, QString()).compatible);
    QVERIFY(!project({jisKana}, {kana}, kRomajiSubmode).compatible);
}

void BasicInputStyleTest::jisKanaKeymapDetection()
{
    const auto entry = [](const QString& name, bool builtin, const QString& filename) {
        return BasicProfileEntry{name, builtin, filename};
    };

    // 組み込みの[JIS Kana]はファイル名で判定する
    QVERIFY(hasJisKanaKeymap({entry(jisKana, true, jisKana)}));
    // ファイル名が空なら名前で判定する
    QVERIFY(hasJisKanaKeymap({entry(jisKana, true, QString())}));
    // 同名のカスタムは組み込みとして扱わない
    QVERIFY(!hasJisKanaKeymap({entry(jisKana, false, QString())}));
    QVERIFY(!hasJisKanaKeymap({entry(jisKana, false, jisKana)}));
    // 他と混在していても、組み込みの[JIS Kana]があれば有効とする
    QVERIFY(hasJisKanaKeymap({entry(japaneseSymbol, true, japaneseSymbol),
                              entry(jisKana, true, jisKana)}));
    QVERIFY(!hasJisKanaKeymap({entry(japaneseSymbol, true, japaneseSymbol),
                               entry(fullwidthSpace, true, fullwidthSpace)}));
    QVERIFY(!hasJisKanaKeymap(QVector<BasicProfileEntry>{}));
}

QTEST_MAIN(BasicInputStyleTest)
#include "basic_input_style_test.moc"
