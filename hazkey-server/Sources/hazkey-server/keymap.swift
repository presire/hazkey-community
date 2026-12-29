import KanaKanjiConverterModule

/// 入力文字から意図文字と上書き入力文字への対応表
///
/// 入力文字をキーにする
///
/// 意図する文字と任意の上書き入力文字の組を値にする
///
/// 上書き入力文字がnilの場合は意図文字をそのまま用いる
typealias Keymap = [Character: (Character, Character?)]

/// JISかな配列の対応表
///
/// 数字と記号の行および英字キーをかなに対応付ける
///
/// シフト面の小書きや句読点も含む
let JISKanaMap: Keymap = [
    "1": ("ぬ", nil),
    "!": ("ぬ", nil),
    "2": ("ふ", nil),
    "\"": ("ふ", nil),
    "3": ("あ", nil),
    "#": ("ぁ", nil),
    "4": ("う", nil),
    "$": ("ぅ", nil),
    "5": ("え", nil),
    "%": ("ぇ", nil),
    "6": ("お", nil),
    "&": ("ぉ", nil),
    "7": ("や", nil),
    "'": ("ゃ", nil),
    "8": ("ゆ", nil),
    "(": ("ゅ", nil),
    "9": ("よ", nil),
    ")": ("ょ", nil),
    "0": ("わ", nil),
    "~": ("を", nil),
    "-": ("ほ", nil),
    "=": ("ほ", nil),
    "^": ("へ", nil),
    "\\": ("ー", nil),
    "q": ("た", nil),
    "Q": ("た", nil),
    "w": ("て", nil),
    "W": ("て", nil),
    "e": ("い", nil),
    "E": ("ぃ", nil),
    "r": ("す", nil),
    "R": ("す", nil),
    "t": ("か", nil),
    "T": ("か", nil),
    "y": ("ん", nil),
    "Y": ("ん", nil),
    "u": ("な", nil),
    "U": ("な", nil),
    "i": ("に", nil),
    "I": ("に", nil),
    "o": ("ら", nil),
    "O": ("ら", nil),
    "p": ("せ", nil),
    "P": ("せ", nil),
    "@": ("゛", nil),
    "`": ("゛", nil),
    "[": ("゜", nil),
    "{": ("「", nil),
    "a": ("ち", nil),
    "A": ("ち", nil),
    "s": ("と", nil),
    "S": ("と", nil),
    "d": ("し", nil),
    "D": ("し", nil),
    "f": ("は", nil),
    "F": ("は", nil),
    "g": ("き", nil),
    "G": ("き", nil),
    "h": ("く", nil),
    "H": ("く", nil),
    "j": ("ま", nil),
    "J": ("ま", nil),
    "k": ("の", nil),
    "K": ("の", nil),
    "l": ("り", nil),
    "L": ("り", nil),
    ";": ("れ", nil),
    "+": ("れ", nil),
    ":": ("け", nil),
    "*": ("け", nil),
    "]": ("む", nil),
    "}": ("」", nil),
    "z": ("つ", nil),
    "Z": ("っ", nil),
    "x": ("さ", nil),
    "X": ("さ", nil),
    "c": ("そ", nil),
    "C": ("そ", nil),
    "v": ("ひ", nil),
    "V": ("ひ", nil),
    "b": ("こ", nil),
    "B": ("こ", nil),
    "n": ("み", nil),
    "N": ("み", nil),
    "m": ("も", nil),
    "M": ("も", nil),
    ",": ("ね", nil),
    "<": ("、", nil),
    ".": ("る", nil),
    ">": ("。", nil),
    "/": ("め", nil),
    "?": ("・", nil),
    "_": ("ろ", nil),
]

/// 「JIS Kana」の句点を全角ピリオドに置き換える対応表
///
/// XKBのかな配列は[。]を直接送るため、[>]と[。]の両方を対象にする
///
/// - Note: [.]は「る」の入力に使用するため、[Fullwidth Period]は代わりにならない
let jisKanaFullwidthPeriodMap: Keymap = [
    ">": ("．", nil),
    "。": ("．", nil),
]

/// 「JIS Kana」の読点を全角カンマに置き換える対応表
///
/// XKBのかな配列は[、]を直接送るため、[<]と[、]の両方を対象にする
///
/// - Note: [,]は「ね」の入力に使用するため、[Fullwidth Comma]は代わりにならない
let jisKanaFullwidthCommaMap: Keymap = [
    "<": ("，", nil),
    "、": ("，", nil),
]

/// キーの種類と届いた文字から、入力するかなへの対応表
typealias JISKanaKeyMap = [Hazkey_Commands_InputChar.JisKanaKey: [Character: Character]]

/// 「JIS Kana」の対応をキーの種類で置き換える表
///
/// [ろ]キーと[¥]キーは同じ文字が届き、[Shift] + [0]キーは配列により[0]が届くため、文字だけでは決まらない
let jisKanaKeyOverrides: JISKanaKeyMap = [
    .ro: ["\\": "ろ"],
    .wo: ["0": "を"],
]

/// どのキーマップにも対応が無い文字を、キーの種類で補う表
let jisKanaKeyFallbacks: JISKanaKeyMap = [
    .yen: ["¥": "ー", "|": "ー"]
]

/// 全角カタカナからひらがなへの対応表
///
/// XKBのかな配列が送るカタカナを、濁点の合成と変換ができるひらがなへ直す
let katakanaToHiraganaMap: Keymap = Dictionary(
    uniqueKeysWithValues: (UInt32(0x30A1)...0x30F6).compactMap { code in
        guard let katakana = Unicode.Scalar(code), let hiragana = Unicode.Scalar(code - 0x60) else {
            return nil
        }
        return (Character(katakana), (Character(hiragana), nil))
    })

/// ASCII数字から全角数字への対応表
///
/// [0]から[9]を全角に変換するために用いる
let fullwidthNumberMap: Keymap = [
    "1": ("１", nil),
    "2": ("２", nil),
    "3": ("３", nil),
    "4": ("４", nil),
    "5": ("５", nil),
    "6": ("６", nil),
    "7": ("７", nil),
    "8": ("８", nil),
    "9": ("９", nil),
    "0": ("０", nil),
]

/// ASCII記号から全角記号への対応表
///
/// [!]や[?]等の記号を全角に変換するために用いる
///
/// - Note: 括弧と引用符を含む従来の一体型の表であり、既存の利用者設定のために残している
///
/// [Basic]タブは括弧と引用符を個別のキーマップへ分離したため、この表を書き込まない
let fullwidthSymbolMap: Keymap = [
    "!": ("！", nil),
    "#": ("＃", nil),
    "$": ("＄", nil),
    "%": ("％", nil),
    "&": ("＆", nil),
    "(": ("（", nil),
    ")": ("）", nil),
    "@": ("＠", nil),
    "*": ("＊", nil),
    ":": ("：", nil),
    ";": ("；", nil),
    "?": ("？", nil),
    "^": ("＾", nil),
    "<": ("＜", nil),
    ">": ("＞", nil),
    "=": ("＝", nil),
    "+": ("＋", nil),
    "_": ("＿", nil),
    "`": ("｀", nil),
    "~": ("〜", nil),
    "|": ("｜", nil),
    "{": ("｛", nil),
    "}": ("｝", nil),
    "\"": ("＂", nil),
    "'": ("＇", nil),
]

/// 括弧と引用符を除いたASCII記号から全角記号への対応表
///
/// [Fullwidth Symbol]の記号変換のうち、括弧と引用符を除いた部分だけを行う
///
/// 括弧と引用符は個別のキーマップで設定できるようにするため、この表には含めない
let fullwidthBasicSymbolMap: Keymap = [
    "!": ("！", nil),
    "#": ("＃", nil),
    "$": ("＄", nil),
    "%": ("％", nil),
    "&": ("＆", nil),
    "@": ("＠", nil),
    "*": ("＊", nil),
    ":": ("：", nil),
    ";": ("；", nil),
    "?": ("？", nil),
    "^": ("＾", nil),
    "<": ("＜", nil),
    ">": ("＞", nil),
    "=": ("＝", nil),
    "+": ("＋", nil),
    "_": ("＿", nil),
    "~": ("〜", nil),
    "|": ("｜", nil),
]

/// ASCII引用符から全角引用符への対応表
///
/// ダブルクォートとシングルクォートとバッククォートを全角に変換するために用いる
let fullwidthQuotationMap: Keymap = [
    "\"": ("＂", nil),
    "'": ("＇", nil),
    "`": ("｀", nil),
]

/// ASCII引用符から組版用引用符への対応表
///
/// ダブルクォートは[”]へ、シングルクォートは[’]へ、バッククォートは[‘]へ固定で割り当てる
///
/// 開き引用符と閉じ引用符は自動で切り替えない
///
/// [“](U+201C)は[”]の変換候補から選ぶ
let typographicQuotationMap: Keymap = [
    "\"": ("”", nil),
    "'": ("’", nil),
    "`": ("‘", nil),
]

/// ASCII括弧から日本語括弧への対応表
///
/// 丸括弧と波括弧を全角に変換し、角括弧を[「]と[」]へ変換するために用いる
let japaneseBracketMap: Keymap = [
    "(": ("（", nil),
    ")": ("）", nil),
    "[": ("「", nil),
    "]": ("」", nil),
    "{": ("｛", nil),
    "}": ("｝", nil),
]

/// ASCII括弧から全角括弧への対応表
///
/// 丸括弧と角括弧と波括弧をそれぞれ全角に変換するために用いる
let fullwidthBracketMap: Keymap = [
    "(": ("（", nil),
    ")": ("）", nil),
    "[": ("［", nil),
    "]": ("］", nil),
    "{": ("｛", nil),
    "}": ("｝", nil),
]

/// ASCII括弧を半角のまま入力するための対応表
///
/// loadKeymapは有効リストの前方を優先する
///
/// そのため、[Japanese Symbol]や従来の全角キーマップより前に置いて括弧変換を打ち消す
///
/// [Japanese Symbol]の角括弧から[「]と[」]への変換も打ち消し、括弧をそのまま入力する
///
/// 意図文字と入力文字が同じkey要素は、コンバータのInputTableでcharacter要素と同様に扱われる
let halfwidthBracketMap: Keymap = [
    "(": ("(", nil),
    ")": (")", nil),
    "[": ("[", nil),
    "]": ("]", nil),
    "{": ("{", nil),
    "}": ("}", nil),
]

/// 日本語約物への対応表
///
/// 角括弧やスラッシュやハイフン等のキーを約物に変換するために用いる
///
/// 変換先は[「]や[」]や[・]や[ー]や[￥]や[、]や[。]である
///
/// - Note: [Halfwidth Bracket]を前方に置くと、角括弧の[「]と[」]への変換は打ち消される
let japaneseSymbolMap: Keymap = [
    "[": ("「", nil),
    "]": ("」", nil),
    "/": ("・", nil),
    "-": ("ー", nil),
    "\\": ("￥", nil),
    ",": ("、", nil),
    ".": ("。", nil),
]

/// 全角ピリオドへの対応表
///
/// [.](ピリオド)を[．](全角ピリオド)に変換するために用いる
let fullwidthPeriodMap: Keymap = [
    ".": ("．", nil)
]

/// 全角カンマへの対応表
///
/// [,](カンマ)を[，](全角カンマ)に変換するために用いる
let fullwidthCommaMap: Keymap = [
    ",": ("，", nil)
]

/// 全角空白への対応表
///
/// [空白]を[　](全角空白)に変換するために用いる
let fullwidthSpaceMap: Keymap = [
    " ": ("　", nil)
]

/// 文字列対応表からInputTableを組み立てる
///
/// キー文字列を1文字ずつのキー要素列に分解する
///
/// 値文字列を文字要素列に変換してInputTable化する
///
/// 追加対応表を併合し、衝突時は既存の先頭要素を優先する
///
/// - Parameters:
///   - base: キー文字列から値文字列への基本対応表
///   - additionalMapping: キー要素列から値要素列への追加対応表
/// - Returns: 変換に用いるInputTable
func constructInputTable(
    _ base: [String: String],
    additionalMapping: [[InputTable.KeyElement]: [InputTable.ValueElement]] = [:]
) -> InputTable {
    var map: [[InputTable.KeyElement]: [InputTable.ValueElement]] =
        Dictionary(
            uniqueKeysWithValues: base.map { key, value in
                (
                    key.map { InputTable.KeyElement.piece(.character($0)) },
                    value.map { InputTable.ValueElement.character($0) }
                )
            })
    map.merge(additionalMapping, uniquingKeysWith: { (first, _) in first })
    return InputTable(baseMapping: map)
}

/// 文節区切りだけを含むInputTable
///
/// 空の基本対応表に文節区切りのみの追加対応を持たせる
let compositionSeparatorTable = constructInputTable(
    [:],
    additionalMapping: [
        [.piece(.compositionSeparator)]: []
    ])

/// ローマ字からかなへの変換表
///
/// [n]と[nn]および文節区切りによる[ん]の確定を含む
///
/// [kk]のような子音重ねを[っk]のような促音付き列に変換する
///
/// [z]と[h]や[j]や[k]や[l]の組み合わせで矢印を入力できる
///
/// [z]と[・]や[ー]や[。]の組み合わせで約物や省略記号を入力できる
let romajiTable = constructInputTable(
    [
        "a": "あ",
        "xa": "ぁ",
        "la": "ぁ",
        "i": "い",
        "xi": "ぃ",
        "li": "ぃ",
        "u": "う",
        "wu": "う",
        "vu": "ゔ",
        "xu": "ぅ",
        "lu": "ぅ",
        "e": "え",
        "xe": "ぇ",
        "le": "ぇ",
        "o": "お",
        "xo": "ぉ",
        "lo": "ぉ",
        "ka": "か",
        "ca": "か",
        "ga": "が",
        "xka": "ゕ",
        "lka": "ゕ",
        "ki": "き",
        "gi": "ぎ",
        "ku": "く",
        "cu": "く",
        "gu": "ぐ",
        "ke": "け",
        "ge": "げ",
        "xke": "ゖ",
        "lke": "ゖ",
        "ko": "こ",
        "co": "こ",
        "go": "ご",
        "sa": "さ",
        "za": "ざ",
        "si": "し",
        "ci": "し",
        "shi": "し",
        "zi": "じ",
        "ji": "じ",
        "su": "す",
        "zu": "ず",
        "se": "せ",
        "ce": "せ",
        "ze": "ぜ",
        "so": "そ",
        "zo": "ぞ",
        "ta": "た",
        "da": "だ",
        "ti": "ち",
        "chi": "ち",
        "di": "ぢ",
        "tu": "つ",
        "tsu": "つ",
        "xtu": "っ",
        "ltu": "っ",
        "xtsu": "っ",
        "ltsu": "っ",
        "du": "づ",
        "te": "て",
        "de": "で",
        "to": "と",
        "do": "ど",
        "na": "な",
        "ni": "に",
        "nu": "ぬ",
        "ne": "ね",
        "no": "の",
        "ha": "は",
        "ba": "ば",
        "pa": "ぱ",
        "hi": "ひ",
        "bi": "び",
        "pi": "ぴ",
        "hu": "ふ",
        "fu": "ふ",
        "bu": "ぶ",
        "pu": "ぷ",
        "he": "へ",
        "be": "べ",
        "pe": "ぺ",
        "ho": "ほ",
        "bo": "ぼ",
        "po": "ぽ",
        "ma": "ま",
        "mi": "み",
        "mu": "む",
        "me": "め",
        "mo": "も",
        "ya": "や",
        "xya": "ゃ",
        "lya": "ゃ",
        "yu": "ゆ",
        "xyu": "ゅ",
        "lyu": "ゅ",
        "yo": "よ",
        "xyo": "ょ",
        "lyo": "ょ",
        "ra": "ら",
        "ri": "り",
        "ru": "る",
        "re": "れ",
        "ro": "ろ",
        "wa": "わ",
        "xwa": "ゎ",
        "lwa": "ゎ",
        "wyi": "ゐ",
        "wye": "ゑ",
        "wo": "を",
        "nn": "ん",
        "ye": "いぇ",
        "va": "ゔぁ",
        "vi": "ゔぃ",
        "ve": "ゔぇ",
        "vo": "ゔぉ",
        "kya": "きゃ",
        "kyu": "きゅ",
        "kye": "きぇ",
        "kyo": "きょ",
        "gya": "ぎゃ",
        "gyu": "ぎゅ",
        "gye": "ぎぇ",
        "gyo": "ぎょ",
        "qa": "くぁ",
        "kwa": "くぁ",
        "qwa": "くぁ",
        "qi": "くぃ",
        "kwi": "くぃ",
        "qwi": "くぃ",
        "qu": "くぅ",
        "kwu": "くぅ",
        "qwu": "くぅ",
        "qe": "くぇ",
        "kwe": "くぇ",
        "qwe": "くぇ",
        "qo": "くぉ",
        "kwo": "くぉ",
        "qwo": "くぉ",
        "gwa": "ぐぁ",
        "gwi": "ぐぃ",
        "gwu": "ぐぅ",
        "gwe": "ぐぇ",
        "gwo": "ぐぉ",
        "sha": "しゃ",
        "sya": "しゃ",
        "shu": "しゅ",
        "syu": "しゅ",
        "she": "しぇ",
        "sye": "しぇ",
        "sho": "しょ",
        "syo": "しょ",
        "ja": "じゃ",
        "zya": "じゃ",
        "jya": "じゃ",
        "jyi": "じぃ",
        "ju": "じゅ",
        "zyu": "じゅ",
        "jyu": "じゅ",
        "je": "じぇ",
        "zye": "じぇ",
        "jye": "じぇ",
        "jo": "じょ",
        "zyo": "じょ",
        "jyo": "じょ",
        "swa": "すぁ",
        "swi": "すぃ",
        "swu": "すぅ",
        "swe": "すぇ",
        "swo": "すぉ",
        "cha": "ちゃ",
        "cya": "ちゃ",
        "tya": "ちゃ",
        "tyi": "ちぃ",
        "cyi": "ちぃ",
        "chu": "ちゅ",
        "cyu": "ちゅ",
        "tyu": "ちゅ",
        "che": "ちぇ",
        "cye": "ちぇ",
        "tye": "ちぇ",
        "cho": "ちょ",
        "cyo": "ちょ",
        "tyo": "ちょ",
        "tsa": "つぁ",
        "tsi": "つぃ",
        "tse": "つぇ",
        "tso": "つぉ",
        "tha": "てゃ",
        "thi": "てぃ",
        "thu": "てゅ",
        "the": "てぇ",
        "tho": "てょ",
        "twa": "とぁ",
        "twi": "とぃ",
        "twu": "とぅ",
        "twe": "とぇ",
        "two": "とぉ",
        "dya": "ぢゃ",
        "dyi": "ぢぃ",
        "dyu": "ぢゅ",
        "dye": "ぢぇ",
        "dyo": "ぢょ",
        "dha": "でゃ",
        "dhi": "でぃ",
        "dhu": "でゅ",
        "dhe": "でぇ",
        "dho": "でょ",
        "dwa": "どぁ",
        "dwi": "どぃ",
        "dwu": "どぅ",
        "dwe": "どぇ",
        "dwo": "どぉ",
        "nya": "にゃ",
        "nyi": "にぃ",
        "nyu": "にゅ",
        "nye": "にぇ",
        "nyo": "にょ",
        "hya": "ひゃ",
        "hyi": "ひぃ",
        "hyu": "ひゅ",
        "hye": "ひぇ",
        "hyo": "ひょ",
        "bya": "びゃ",
        "byi": "びぃ",
        "byu": "びゅ",
        "bye": "びぇ",
        "byo": "びょ",
        "pya": "ぴゃ",
        "pyi": "ぴぃ",
        "pyu": "ぴゅ",
        "pye": "ぴぇ",
        "pyo": "ぴょ",
        "fa": "ふぁ",
        "hwa": "ふぁ",
        "fwa": "ふぁ",
        "fi": "ふぃ",
        "hwi": "ふぃ",
        "fwi": "ふぃ",
        "fwu": "ふぅ",
        "fe": "ふぇ",
        "hwe": "ふぇ",
        "fwe": "ふぇ",
        "fo": "ふぉ",
        "hwo": "ふぉ",
        "fwo": "ふぉ",
        "fya": "ふゃ",
        "fyu": "ふゅ",
        "fyo": "ふょ",
        "mya": "みゃ",
        "myi": "みぃ",
        "myu": "みゅ",
        "mye": "みぇ",
        "myo": "みょ",
        "rya": "りゃ",
        "ryi": "りぃ",
        "ryu": "りゅ",
        "rye": "りぇ",
        "ryo": "りょ",
        "wi": "うぃ",
        "we": "うぇ",
        "wha": "うぁ",
        "whi": "うぃ",
        "whu": "う",
        "whe": "うぇ",
        "who": "うぉ",
        "bb": "っb",
        "cc": "っc",
        "dd": "っd",
        "ff": "っf",
        "gg": "っg",
        "hh": "っh",
        "jj": "っj",
        "kk": "っk",
        "ll": "っl",
        "mm": "っm",
        "pp": "っp",
        "qq": "っq",
        "rr": "っr",
        "ss": "っs",
        "tt": "っt",
        "vv": "っv",
        "ww": "っw",
        "xx": "っx",
        "yy": "っy",
        "zz": "っz",
        "ny": "ny",
        "xn": "ん",
        "zh": "←",
        "zj": "↓",
        "zk": "↑",
        "zl": "→",
        "z・": "・",
        "zー": "〜",
        "z。": "…",
        "z．": "…",
    ],
    additionalMapping: [
        [.piece(.character("n")), .piece(.compositionSeparator)]: [.character("ん")],
        [.piece(.character("n")), .any1]: [.character("ん"), .any1],
    ])

/// かな入力用の変換表
///
/// かなと濁点や半濁点の組み合わせを濁音や半濁音に変換する
///
/// [か]と[゛]は[が]に、[は]と[゜]は[ぱ]に対応する
let kanaTable = constructInputTable([
    "う゛": "ゔ",
    "か゛": "が",
    "き゛": "ぎ",
    "く゛": "ぐ",
    "け゛": "げ",
    "こ゛": "ご",
    "さ゛": "ざ",
    "し゛": "じ",
    "す゛": "ず",
    "せ゛": "ぜ",
    "そ゛": "ぞ",
    "た゛": "だ",
    "ち゛": "ぢ",
    "つ゛": "づ",
    "て゛": "で",
    "と゛": "ど",
    "は゛": "ば",
    "ひ゛": "び",
    "ふ゛": "ぶ",
    "へ゛": "べ",
    "ほ゛": "ぼ",
    "は゜": "ぱ",
    "ひ゜": "ぴ",
    "ふ゜": "ぷ",
    "へ゜": "ぺ",
    "ほ゜": "ぽ",
    "ゝ゛": "ゞ",
    "ヽ゛": "ヾ",
    "〱゛": "〲",
])
