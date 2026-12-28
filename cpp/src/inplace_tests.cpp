// 書き戻し（inplace.hpp）の試験。モデル・辞書なしで動く（確定語は固定で与える）。
//
// 合成の docx / xlsx / pptx / csv / txt をメモリ上で組み立て、置換したあとに
//   1. 既存の抽出器（ooxml::extract_docx 等）で読み直して、名前が消えトークンが入っていること
//   2. 安全ゲート（gate_entries）が空であること
//   3. 形式固有の落とし穴: run に割れた名前・ふりがな（rPh）・共有文字列の孤児・文書プロパティ
//      の作成者・ヘッダー/フッター・数値セルの電話番号・cp932 の往復
// を確かめる。データはすべて架空。
#include <cstdio>
#include <string>
#include <vector>

#include "inplace.hpp"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  std::printf("  [%s] %s\n", ok ? "ok" : "NG", what);
  if (!ok) ++failures;
}

bool contains(const std::string& s, const std::string& sub) { return s.find(sub) != std::string::npos; }

std::vector<inplace::ZipEntry> make_zip(const std::vector<std::pair<std::string, std::string>>& parts) {
  std::vector<inplace::ZipEntry> es;
  for (const auto& [n, d] : parts) es.push_back({n, d, false});
  return es;
}

/// 置換 → ZIP 組み直し → 読み直し。bytes を返す（空なら失敗）。
std::string roundtrip(const std::vector<inplace::ZipEntry>& es, const std::string& kind, inplace::Masker& m,
                      inplace::Result& r) {
  r = inplace::rewrite_ooxml(es, kind, m);
  if (!r.error.empty()) { std::printf("    error: %s\n", r.error.c_str()); return {}; }
  return r.bytes;
}

std::string part_of(const std::string& zip_bytes, const std::string& name) {
  std::vector<inplace::ZipEntry> es;
  std::string err;
  if (!inplace::zip_load(zip_bytes, es, err)) return {};
  const auto* e = inplace::find_entry(es, name);
  return e ? e->data : std::string();
}

// Masker はコピーも移動もできない（PCRE2 のハンドル持ち）。prvalue で返して確実にその場で構築する
inplace::Masker masker(std::vector<tokenizer::ConfirmedTerm> terms) { return inplace::Masker(std::move(terms)); }

const char* CT_DOCX =
    R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="xml" ContentType="application/xml"/><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/></Types>)";

// ---------------------------------------------------------------- docx
void test_docx() {
  std::printf("docx\n");
  // 「山田」「太郎」が別 run。ヘッダーに電話。コメント著者。作成者。削除履歴。
  const std::string document =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body>)"
      R"(<w:p><w:r><w:t>担当は</w:t></w:r><w:r><w:rPr><w:b/></w:rPr><w:t>山田</w:t></w:r><w:r><w:t>太郎</w:t></w:r><w:r><w:t xml:space="preserve"> です。</w:t></w:r></w:p>)"
      R"(<w:p><w:r><w:t>株式会社サンプル商事へ連絡: taro@example.jp</w:t></w:r></w:p>)"
      R"(<w:p><w:del w:id="1" w:author="佐藤 花子" w:date="2026-01-01T00:00:00Z"><w:r><w:delText>旧担当 鈴木一郎</w:delText></w:r></w:del></w:p>)"
      R"(<w:p><w:r><w:t>関係ない段落</w:t></w:r></w:p>)"
      R"(</w:body></w:document>)";
  const std::string header =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<w:hdr xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:p><w:r><w:t>連絡先 03-1234-5678</w:t></w:r></w:p></w:hdr>)";
  const std::string core =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<cp:coreProperties xmlns:cp="http://schemas.openxmlformats.org/package/2006/metadata/core-properties" xmlns:dc="http://purl.org/dc/elements/1.1/">)"
      R"(<dc:creator>山田太郎</dc:creator><cp:lastModifiedBy>佐藤 花子</cp:lastModifiedBy><dc:title>議事録</dc:title></cp:coreProperties>)";
  auto es = make_zip({{"[Content_Types].xml", CT_DOCX}, {"word/document.xml", document},
                      {"word/header1.xml", header}, {"docProps/core.xml", core}});
  auto m = masker({{"山田太郎", "PERSON"}, {"株式会社サンプル商事", "ORGANIZATION"}, {"鈴木一郎", "PERSON"}});
  inplace::Result r;
  const std::string out = roundtrip(es, "docx", m, r);
  check(!out.empty() && r.changed, "書き戻しが成功して内容が変わった");
  check(r.leaks.empty(), "安全ゲートに残りがない");
  const std::string doc = part_of(out, "word/document.xml");
  check(!contains(doc, "山田") && !contains(doc, "太郎"), "run に割れた名前が消えた");
  check(contains(doc, "[人名1]") || contains(doc, "[人名2]"), "人名トークンが入った");
  check(contains(doc, "担当は") && contains(doc, " です。"), "周囲のテキストは残る");
  check(!contains(doc, "taro@example.jp") && contains(doc, "[メール1]"), "メールが伏せられた");
  check(!contains(doc, "サンプル商事") && contains(doc, "[会社名1]"), "会社名が伏せられた");
  check(!contains(doc, "佐藤 花子") && !contains(doc, "鈴木一郎"), "削除履歴の本文と著者が伏せられた");
  check(contains(doc, "関係ない段落"), "無関係の段落はそのまま");
  const std::string hdr = part_of(out, "word/header1.xml");
  check(!contains(hdr, "03-1234-5678") && contains(hdr, "[電話1]"), "ヘッダーの電話が伏せられた");
  const std::string cp = part_of(out, "docProps/core.xml");
  check(!contains(cp, "山田太郎") && !contains(cp, "佐藤 花子") && contains(cp, "議事録"), "文書プロパティの作成者だけ伏せられた");
  // 既存の抽出器でも読める（壊れた ZIP/XML になっていない）
  {
    const std::string tmp = "inplace_test_tmp.docx";
    fileio::write_all(tmp, out);
    const std::string text = ooxml::extract_docx(tmp);
    fileio::remove_file(tmp);
    check(contains(text, "[人名") && !contains(text, "山田"), "extract_docx で読み直せる");  // 著者属性が先に [人名1] を取るので番号は固定しない
  }
  // 残存を作る: 置換に失敗する語（確定語に無い）が mapping にあれば gate が鳴ることの確認
  {
    auto m2 = masker({});
    m2.tok.assign("関係ない段落", "PERSON");  // 置換せず mapping にだけ載せる
    inplace::Result r2 = inplace::rewrite_ooxml(es, "docx", m2);
    check(!r2.leaks.empty(), "残存があれば安全ゲートが鳴る");
  }
}

// ---------------------------------------------------------------- xlsx
void test_xlsx() {
  std::printf("xlsx\n");
  // 共有文字列: 0 氏名 / 1 電話 / 2 備考 / 3 山田太郎(ふりがな付き) / 4 佐藤 花子 / 5 担当: 山田太郎 / 6 特になし
  const std::string sst =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<sst xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" count="8" uniqueCount="7">)"
      R"(<si><t>氏名</t></si><si><t>電話</t></si><si><t>備考</t></si>)"
      R"(<si><t>山田太郎</t><rPh sb="0" eb="2"><t>ヤマダ</t></rPh><rPh sb="2" eb="4"><t>タロウ</t></rPh><phoneticPr fontId="1"/></si>)"
      R"(<si><r><t>佐藤</t></r><r><rPr><b/></rPr><t xml:space="preserve"> 花子</t></r></si>)"
      R"(<si><t>担当: 山田太郎</t></si><si><t>特になし</t></si></sst>)";
  // A: 氏名（共有文字列） B: 電話（数値セル） C: 備考（共有文字列）
  const std::string sheet =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheetData>)"
      R"(<row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1" t="s"><v>1</v></c><c r="C1" t="s"><v>2</v></c></row>)"
      R"(<row r="2"><c r="A2" t="s"><v>3</v></c><c r="B2"><v>9012345678</v></c><c r="C2" t="s"><v>5</v></c></row>)"
      R"(<row r="3"><c r="A3" t="s"><v>4</v></c><c r="B3"><v>312345678</v></c><c r="C3" t="s"><v>6</v></c></row>)"
      R"(</sheetData><headerFooter><oddFooter>&amp;L作成 山田太郎</oddFooter></headerFooter></worksheet>)";
  const std::string wb =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="顧客" sheetId="1" r:id="rId1"/></sheets></workbook>)";
  const std::string rels =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/sharedStrings" Target="sharedStrings.xml"/></Relationships>)";
  auto es = make_zip({{"[Content_Types].xml", CT_DOCX}, {"xl/workbook.xml", wb}, {"xl/_rels/workbook.xml.rels", rels},
                      {"xl/worksheets/sheet1.xml", sheet}, {"xl/sharedStrings.xml", sst}});
  // NER が「山田太郎」だけ拾った想定（佐藤 花子は列指定で丸ごと伏せられるはず）
  auto m = masker({{"山田太郎", "PERSON"}});
  inplace::Result r;
  const std::string out = roundtrip(es, "xlsx", m, r);
  check(!out.empty() && r.changed, "書き戻しが成功して内容が変わった");
  check(r.leaks.empty(), "安全ゲートに残りがない");
  const std::string sh = part_of(out, "xl/worksheets/sheet1.xml");
  const std::string ss = part_of(out, "xl/sharedStrings.xml");
  check(!contains(sh + ss, "山田太郎") && !contains(sh + ss, "佐藤"), "氏名列の値が消えた（共有文字列の孤児も）");
  check(!contains(ss, "ヤマダ") && !contains(ss, "タロウ"), "ふりがなも消えた");
  check(!contains(sh, "9012345678") && !contains(sh, "312345678") && contains(sh, "[電話"), "電話列の数値セルが伏せられた");
  check(contains(sh, "inlineStr"), "変わったセルは inlineStr になった");
  check(contains(ss, "特になし") || contains(sh, "特になし"), "無関係の備考は残る");
  check(!contains(sh, "作成 山田太郎") && contains(sh, "作成 [人名"), "フッターの名前が伏せられた");
  check(contains(sh, "担当: [人名") || contains(ss, "担当: [人名"), "自由記述の中の名前が伏せられた");
  // 既存の抽出器で読み直す
  {
    const std::string tmp = "inplace_test_tmp.xlsx";
    fileio::write_all(tmp, out);
    const std::string prose = ooxml::read_xlsx_prose(tmp);
    const auto rows = ooxml::read_xlsx_sheet_rows(tmp, "");
    fileio::remove_file(tmp);
    check(contains(prose, "氏名") && contains(prose, "[人名1]") && !contains(prose, "山田"), "read_xlsx_prose で読み直せる");
    check(rows.size() == 3 && rows[1].size() == 3 && rows[1][0].rfind("[人名", 0) == 0, "列位置が保たれている");
  }
}

// ---------------------------------------------------------------- pptx
void test_pptx() {
  std::printf("pptx\n");
  const std::string slide =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<p:sld xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"><p:cSld><p:spTree>)"
      R"(<p:sp><p:nvSpPr><p:cNvPr id="2" name="タイトル 山田太郎"/></p:nvSpPr><p:txBody><a:p><a:r><a:t>発表者: </a:t></a:r><a:r><a:rPr b="1"/><a:t>山田</a:t></a:r><a:r><a:t>太郎</a:t></a:r></a:p></p:txBody></p:sp>)"
      R"(</p:spTree></p:cSld></p:sld>)";
  const std::string notes =
      R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)"
      R"(<p:notes xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"><p:cSld><p:spTree>)"
      R"(<p:sp><p:nvSpPr><p:cNvPr id="3" name="ノート"/><p:nvPr><p:ph type="body"/></p:nvPr></p:nvSpPr><p:txBody><a:p><a:r><a:t>〒100-0001 連絡は 090-1111-2222</a:t></a:r></a:p></p:txBody></p:sp>)"
      R"(</p:spTree></p:cSld></p:notes>)";
  auto es = make_zip({{"[Content_Types].xml", CT_DOCX}, {"ppt/slides/slide1.xml", slide},
                      {"ppt/notesSlides/notesSlide1.xml", notes}});
  auto m = masker({{"山田太郎", "PERSON"}});
  inplace::Result r;
  const std::string out = roundtrip(es, "pptx", m, r);
  check(!out.empty() && r.changed && r.leaks.empty(), "書き戻し成功・残りなし");
  const std::string s = part_of(out, "ppt/slides/slide1.xml");
  check(!contains(s, "山田") && contains(s, "発表者: ") && contains(s, "[人名1]"), "run に割れた名前が消え、前の文は残る");
  check(contains(s, R"(name="タイトル [人名1]")"), "図形名の名前も伏せられた");
  const std::string n = part_of(out, "ppt/notesSlides/notesSlide1.xml");
  check(!contains(n, "100-0001") && !contains(n, "090-1111-2222") && contains(n, "[郵便番号1]") && contains(n, "[電話1]"),
        "ノートの郵便番号・電話が伏せられた");
  {
    const std::string tmp = "inplace_test_tmp.pptx";
    fileio::write_all(tmp, out);
    const std::string text = ooxml::extract_pptx(tmp);
    fileio::remove_file(tmp);
    check(contains(text, "[人名1]") && contains(text, "[ノート]"), "extract_pptx で読み直せる");
  }
}

// ---------------------------------------------------------------- csv / txt
void test_csv_txt() {
  std::printf("csv / txt\n");
  {
    const std::string csv =
        "顧客ID,氏名,メール,備考\r\n"
        "1,山田太郎,taro@example.jp,初回\r\n"
        "2,\"佐藤, 花子\",hanako@example.jp,\"担当: 山田太郎\"\r\n";
    auto m = masker({{"山田太郎", "PERSON"}});
    inplace::Result r = inplace::rewrite_csv(csv, m);
    check(r.changed && r.leaks.empty(), "csv: 書き戻し成功・残りなし");
    check(!contains(r.bytes, "山田太郎") && !contains(r.bytes, "佐藤, 花子") && !contains(r.bytes, "example.jp"), "csv: 氏名列・メール列が消えた");
    check(contains(r.bytes, "\"[人名") || contains(r.bytes, ",[人名"), "csv: 人名トークンが入った");
    check(contains(r.bytes, "\r\n") && contains(r.bytes, "顧客ID,氏名,メール,備考"), "csv: 改行コードと見出し行は保たれる");
    // 「顧客ID」列の 1・2 は弱い値: 自分のセルでは伏せる（列指定なので）が、他のセルの「1」には波及しない
    check(contains(r.bytes, "[識別子1],") && contains(r.bytes, "[識別子2],") && contains(r.bytes, "初回"), "csv: ID 列は伏せるが弱い値は他へ波及しない");
  }
  {
    // ID 列の判定: 「社員番号」は ID 列。5 桁以上は伏せる
    const std::string csv = "社員番号,氏名\n10001,山田太郎\n10002,鈴木一郎\n";
    auto m = masker({});
    inplace::Result r = inplace::rewrite_csv(csv, m);
    check(r.changed && !contains(r.bytes, "10001") && contains(r.bytes, "[識別子1]"), "csv: 社員番号列は識別子として伏せられる");
    check(!contains(r.bytes, "山田太郎") && !contains(r.bytes, "鈴木一郎"), "csv: 見出し「氏名」で NER 無しでも列ごと伏せられる");
  }
  {
    const std::string txt = "担当: 山田太郎（03-1234-5678）\n";
    auto m = masker({{"山田太郎", "PERSON"}});
    inplace::Result r = inplace::rewrite_text(txt, m);
    check(r.changed && r.bytes == "担当: [人名1]（[電話1]）\n", "txt: 置換結果が期待どおり");
    auto m2 = masker({});
    inplace::Result r2 = inplace::rewrite_text("何もない\n", m2);
    check(!r2.changed && r2.leaks.empty(), "txt: 変化が無ければ changed=false");
  }
  {
    // cp932 の往復（Windows のみ確実。POSIX は iconv が無ければ UTF-8 で書く）
    std::string sjis;
    const std::string u8 = "担当: 山田太郎\r\n";
    if (inplace::utf8_to_cp932(u8, sjis)) {
      auto m = masker({{"山田太郎", "PERSON"}});
      inplace::Result r = inplace::rewrite_text(sjis, m);
      std::string back;
      check(r.changed && encoding::cp932_to_utf8(r.bytes, back) && back == "担当: [人名1]\r\n", "cp932 のまま書き戻せる");
    } else {
      std::printf("  [skip] cp932 の往復（この環境では変換表が無い）\n");
    }
  }
}

// ---------------------------------------------------------------- 列種別
void test_columns() {
  std::printf("列種別\n");
  check(inplace::suggest_from_header("氏　名") == "PERSON", "見出し: 氏名（全角空白入り）");
  check(inplace::suggest_from_header("Ｅ－ＭＡＩＬ") == "EMAIL", "見出し: 全角 E-MAIL");
  check(inplace::suggest_from_header("郵便番号").empty(), "見出し: 郵便番号は列にしない");
  check(inplace::suggest_from_header("電話番号") == "PHONE", "見出し: 電話番号は電話");
  check(inplace::suggest_from_header("社員No.") == "ID", "見出し: No. は識別子");
  check(inplace::suggest_from_header("単価").empty(), "見出し: 無関係");
  // 密度: 見出しが曖昧でも 6 割以上がメールなら EMAIL
  std::vector<std::vector<std::string>> rows = {{"連絡", "値"}, {"a@example.jp", "x"}, {"b@example.jp", "y"}, {"なし", "z"}};
  const auto kinds = inplace::suggest_column_kinds(rows, 0, {});
  check(kinds.count(0) && kinds.at(0) == "EMAIL" && !kinds.count(1), "密度でメール列と判定");
  // データ行 1 行では列指定しない（フォーム対策）
  std::vector<std::vector<std::string>> one = {{"氏名", "部署"}, {"山田太郎", "営業"}};
  check(inplace::suggest_column_kinds(one, 0, {}).empty(), "データ 1 行の表は列指定しない");
}

}  // namespace

int main() {
  test_docx();
  test_xlsx();
  test_pptx();
  test_csv_txt();
  test_columns();
  std::printf(failures ? "\n  === inplace_tests: FAIL (%d) ===\n" : "\n  === inplace_tests: PASS ===\n", failures);
  return failures ? 1 : 0;
}
