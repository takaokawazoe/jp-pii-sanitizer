// jp-pii-sanitizer CLI (Phase A: prose documents).
//
// Subcommands:
//   detect  <files...> [-o cand.jsonl]                 candidates -> JSONL
//   mask    <files...> [--candidates cand.jsonl]        sanitize -> text
//                      [--reversible --mapping map.jsonl] [-o out.txt]
//   restore --mapping map.jsonl [-i in.txt] [-o out.txt]   token text -> real names
//   sanitize-tree <dir> [--backup DIR | --no-backup] [--report F] [--dry-run] ...
//                      フォルダ配下を 1 件ずつ**上書き**（書き戻し: inplace.hpp）
//
// The candidate JSONL is the authority: `mask --candidates f` masks exactly the
// terms in f (+ the always-automatic email/phone/postal), no model needed.
// `mask` with no candidates auto-detects and masks every candidate (opt-out).
// Human review is the user's workflow (edit the JSONL between detect and mask).
//
// Reuses the library headers directly (not the GUI facade core.hpp), so it also
// ingests .msg (this TU pulls in Aspose) and builds without WebView2 -> the CLI
// is cross-platform. The per-doc candidate merge mirrors appcore::Core::extract.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>  // CommandLineToArgvW（Windows は argv が cp932 なので UTF-16 から作り直す）
#else
#include <termios.h>   // パスフレーズ入力のエコー抑止
#include <unistd.h>
#endif

#include <sodium.h>  // sodium_memzero（パスフレーズの後始末）

#include "data_root.hpp"  // models ディレクトリの解決（ヘルパーと共有）
#include "eml.hpp"
#include "extractors.hpp"
#include "file_io.hpp"
#include "hf_ner.hpp"
#include "inplace.hpp"
#include "json.hpp"
#include "mapping_io.hpp"
#include "msg.hpp"
#include "numparse.hpp"
#include "ooxml.hpp"
#include "pdf.hpp"
#include "step2.hpp"
#include "step5.hpp"
#include "sudachi_shim.hpp"
#include "tokenizer.hpp"
#include "utf8.hpp"

namespace {

using nlohmann::json;

// ---------------------------------------------------------------- utilities
std::string to_lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}
std::string ext_of(const std::string& path) {
  const auto slash = path.find_last_of("/\\");
  const auto dot = path.find_last_of('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
  return to_lower(path.substr(dot + 1));
}
std::string basename_of(const std::string& path) {
  const auto slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

#ifdef _WIN32
std::string wide_to_utf8(const wchar_t* w) {
  if (!w) return {};
  const int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (len <= 0) return {};
  std::string out(static_cast<std::size_t>(len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
  return out;
}
#endif

// **素の std::ifstream で存在確認しないこと。** MSVC はナローパスを ANSI(cp932) と
// して解釈するため、日本語を含むパスで必ず false になる。fileio はワイド版で開く。
bool file_exists(const std::string& p) { return fileio::exists(p); }

std::string read_stream(std::istream& in) {
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// ---------------------------------------------------------------- passphrase
// 対応表のパスフレーズ（docs/mapping-encryption.md）。
//
// **`--passphrase` のような平文フラグは作らない。** プロセス一覧とシェル履歴に残るため。
// 受け口はファイルか端末入力のみ。端末入力はエコーを止める。
std::string read_passphrase_from_file(const std::string& path) {
  const std::string body = fileio::read_all(path);
  if (body.empty() && !file_exists(path))
    throw std::runtime_error("パスフレーズファイルが読めません: " + path);
  // **BOM を落とすこと。** Windows のエディタ（メモ帳等）は UTF-8 保存で BOM を付ける。
  // 残したままだと、同じ文字列を端末で打ったときと別のパスフレーズになり、
  // 「合っているはずなのに開けない」という追いにくい失敗になる（実測で踏んだ）。
  std::string s = mapping_io::detail::strip_bom(body);
  // 1行目だけを使う（末尾の改行はエディタが必ず付けるので落とす）
  const auto nl = s.find('\n');
  if (nl != std::string::npos) s.resize(nl);
  if (!s.empty() && s.back() == '\r') s.pop_back();
  return s;
}

std::string prompt_passphrase(const char* label) {
  std::fprintf(stderr, "%s", label);
  std::fflush(stderr);
  std::string s;
#ifdef _WIN32
  HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
  DWORD mode = 0;
  const bool tty = (h != INVALID_HANDLE_VALUE) && GetConsoleMode(h, &mode);
  if (tty) SetConsoleMode(h, mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
  std::getline(std::cin, s);
  if (tty) SetConsoleMode(h, mode);
#else
  termios old{};
  const bool tty = ::tcgetattr(STDIN_FILENO, &old) == 0;
  if (tty) {
    termios quiet = old;
    quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
  }
  std::getline(std::cin, s);
  if (tty) ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
#endif
  std::fprintf(stderr, "\n");
  if (!s.empty() && s.back() == '\r') s.pop_back();
  return s;
}

/// 使い終わったパスフレーズを消す。スワップ・休止までは届かない best-effort。
void wipe(std::string& s) {
  if (!s.empty()) sodium_memzero(s.data(), s.size());
  s.clear();
}

// ---------------------------------------------------------------- engine
// 必要なぶんだけ遅延ロードする（restore は何も要らない・mask --candidates は sudachi のみ）。
struct Engine {
  std::string data_root;
  std::map<std::string, std::string> label_map;
  std::unique_ptr<step2::Patterns> patterns;
  std::unique_ptr<sudachi::Analyzer> sd;
  std::unique_ptr<hf::Ner> ner;

  explicit Engine(std::string root) : data_root(std::move(root)) {}

  void load_patterns() {
    if (patterns) return;
    const std::string pj = fileio::read_all(data_root + "/patterns.json");
    if (pj.empty()) throw std::runtime_error("patterns.json が読めません: " + data_root);
    const json pjson = json::parse(pj);
    std::map<std::string, std::string> pats;
    for (auto it = pjson["patterns"].begin(); it != pjson["patterns"].end(); ++it)
      pats[it.key()] = it.value().get<std::string>();
    patterns = std::make_unique<step2::Patterns>(pats);
    for (auto it = pjson["label_map"].begin(); it != pjson["label_map"].end(); ++it)
      label_map[it.key()] = it.value().get<std::string>();
  }
  void load_sudachi() {
    if (sd) return;
    const std::string res = data_root + "/sudachi/resources";
    sd = std::make_unique<sudachi::Analyzer>(res + "/sudachi.json", res,
                                             data_root + "/sudachi/system.dic");
  }
  void load_ner() {
    if (ner) return;
    load_patterns();
    ner = std::make_unique<hf::Ner>(data_root + "/model_fp16.onnx",
                                    data_root + "/tokenizer.json",
                                    data_root + "/labels.json", label_map);
  }
};

// ---------------------------------------------------------------- ingestion
step5::FileResult ingest(const std::string& path) {
  step5::FileResult fr;
  fr.source = basename_of(path);
  try {
    const std::string e = ext_of(path);
    if (e == "docx") { fr.kind = "docx"; fr.text = ooxml::extract_docx(path); }
    else if (e == "pptx") { fr.kind = "pptx"; fr.text = ooxml::extract_pptx(path); }
    else if (e == "xlsx") { fr.kind = "xlsx-prose"; fr.text = ooxml::read_xlsx_prose(path); }
    else if (e == "pdf") { fr.kind = "pdf"; fr.text = pdf::extract_pdf(path); }
    else if (e == "txt" || e == "csv" || e == "md") { fr.kind = "text"; fr.text = extractors::extract_plain(path); }
    else if (e == "msg") {
      const auto r = msg::extract_msg(path);
      fr.kind = "msg";
      // 本文＋添付ファイル名。**添付の中身は展開しない**（設計判断・docs/cli.md）。
      // ファイル名自体が PII を持つので検知対象には載せる。GUI と同じヘルパを使う。
      fr.text = msg::body_with_attachment_names(r);
      fr.attachments = msg::attachment_names(r);
    }
    else if (e == "eml") {
      // .eml は RFC 5322 のテキストなので自前で読む（Aspose は要らない）。
      // 添付の扱いは .msg と同じ: 本文＋ファイル名まで、中身は展開しない。
      const auto r = eml::extract_eml(path);
      fr.kind = "eml";
      fr.text = eml::body_with_attachment_names(r);
      fr.attachments = r.attachments;
      fr.error = r.error;
    }
    else { fr.kind = "skipped"; fr.text = ""; }
  } catch (const std::exception& ex) {
    fr.kind = "skipped";
    fr.text.clear();
    // **失敗理由を text に入れない。** text は bundle_blocks でそのまま出力へ束ねられるので、
    // 例外メッセージ（生テキストを含みうる）がマスク済みの本文に紛れ込む。
    fr.error = ex.what();
  }
  // テキスト化の出口で UTF-8 を保証する。入口の復号だけでは PDF の孤立サロゲートや
  // 壊れた OOXML を拾えず、下流で PCRE2 が黙って0件を返し Rust シムが例外を投げる。
  fr.text = utf8::repair(fr.text);
  return fr;
}

// ---------------------------------------------------------------- tables (Phase B)
// 表マスクは列単位（tokenize_table）。prose と同じ 1 つの Tokenizer に流すので対応表は
// 共有され、docx の田中と xlsx の田中が同じトークンになる（別呼び出しなら衝突していた）。
struct TableSpec {
  std::string sheet;   // xlsx: シート名（空=先頭）
  int header_row = 0;  // 1始まり・0=自動
  std::vector<std::string> name_cols, company_cols;  // 見出し名 or 1始まり列番号
};

bool all_digits(const std::string& s) {
  return !s.empty() && std::all_of(s.begin(), s.end(),
                                   [](unsigned char c) { return std::isdigit(c) != 0; });
}

// 見出し名 or 1始まり列番号 → 見出し名のリスト（tokenize_table は名前で照合する）
std::vector<std::string> resolve_cols(const std::vector<std::string>& headers,
                                      const std::vector<std::string>& specs) {
  std::vector<std::string> out;
  for (const auto& s : specs) {
    if (all_digits(s)) {
      const int idx = numparse::to_int(s, 0) - 1;  // 桁あふれで例外を投げない
      if (idx >= 0 && idx < static_cast<int>(headers.size())) out.push_back(headers[idx]);
    } else {
      out.push_back(s);
    }
  }
  return out;
}

extractors::Table build_table(const std::vector<std::vector<std::string>>& rows,
                              const TableSpec& spec) {
  if (spec.header_row > 0) {  // 見出し行を明示指定（1始まりのシート行番号）
    extractors::Table t;
    const std::size_t hi = static_cast<std::size_t>(spec.header_row - 1);
    if (hi < rows.size()) {
      t.headers = rows[hi];
      for (std::size_t i = hi + 1; i < rows.size(); ++i) {
        bool any = false;
        for (const auto& c : rows[i]) if (!c.empty()) { any = true; break; }
        if (any) t.rows.push_back(rows[i]);  // 全セル空の行は落とす（要約件数を正しく）
      }
    }
    return t;
  }
  // 自動: 名前指定の列を wanted に渡して見出し行検出を助ける
  std::vector<std::string> wanted;
  for (const auto& s : spec.name_cols) if (!all_digits(s)) wanted.push_back(s);
  for (const auto& s : spec.company_cols) if (!all_digits(s)) wanted.push_back(s);
  return extractors::rows_to_table(rows, wanted);
}

step5::FileResult ingest_table(const std::string& path, const TableSpec& spec) {
  step5::FileResult fr;
  fr.source = basename_of(path);
  fr.has_table = true;
  const std::string e = ext_of(path);
  std::vector<std::vector<std::string>> rows;
  try {
    if (e == "csv") { fr.kind = "csv-table"; rows = extractors::read_csv_rows(path); }
    else if (e == "xlsx") { fr.kind = "xlsx-table"; rows = ooxml::read_xlsx_sheet_rows(path, spec.sheet); }
    else { fr.kind = "skipped"; return fr; }
  } catch (const std::exception& ex) {
    fr.kind = "skipped";
    fr.error = ex.what();  // text には入れない（出力へ束ねられるため）
    return fr;
  }
  const auto t = build_table(rows, spec);
  fr.headers = t.headers;
  fr.rows = t.rows;
  fr.name_cols = resolve_cols(t.headers, spec.name_cols);
  fr.company_cols = resolve_cols(t.headers, spec.company_cols);
  return fr;
}

std::map<std::string, TableSpec> read_tables_jsonl(const std::string& path) {
  const std::string body = fileio::read_all(path);
  if (body.empty() && !file_exists(path))
    throw std::runtime_error("--tables ファイルが読めません: " + path);
  std::map<std::string, TableSpec> out;
  std::istringstream in(body);
  std::string line;
  std::size_t ln = 0;
  while (std::getline(in, line)) {
    ++ln;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::size_t s = line.find_first_not_of(" \t");
    if (s == std::string::npos || line[s] == '#') continue;
    try {
      const json j = json::parse(line);
      const std::string file = j.value("file", std::string());
      if (file.empty()) continue;
      TableSpec ts;
      ts.sheet = j.value("sheet", std::string());
      ts.header_row = j.value("header_row", 0);
      auto load_cols = [&](const char* key, std::vector<std::string>& dst) {
        if (!j.contains(key)) return;
        for (const auto& v : j[key]) {
          if (v.is_string()) dst.push_back(v.get<std::string>());
          else if (v.is_number_integer()) dst.push_back(std::to_string(v.get<int>()));
        }
      };
      load_cols("name_cols", ts.name_cols);
      load_cols("company_cols", ts.company_cols);
      out[basename_of(file)] = ts;
    } catch (const std::exception& ex) {
      throw std::runtime_error("--tables JSONL " + std::to_string(ln) + " 行目を解釈できません: " + ex.what());
    }
  }
  return out;
}

// 見出し語から列種別を推測（skeleton の初期値・人が最終編集する）
std::string guess_col_kind(const std::string& header) {
  static const std::vector<std::string> name_kw = {
      "氏名", "名前", "担当", "姓名", "顧客名", "会員名", "氏 名", "name", "Name"};
  static const std::vector<std::string> comp_kw = {
      "会社", "取引先", "法人", "企業", "組織", "得意先", "屋号", "company", "Company"};
  for (const auto& k : name_kw) if (header.find(k) != std::string::npos) return "name";
  for (const auto& k : comp_kw) if (header.find(k) != std::string::npos) return "company";
  return "";
}

json skeleton_entry(const std::string& file, const std::string& sheet,
                    const std::vector<std::string>& headers, int header_row_1based) {
  json j;
  j["file"] = file;
  if (!sheet.empty()) j["sheet"] = sheet;
  j["header_row"] = header_row_1based;
  json ncols = json::array(), ccols = json::array();
  for (const auto& h : headers) {
    if (utf8::trim(h).empty()) continue;
    const std::string k = guess_col_kind(h);
    if (k == "name") ncols.push_back(h);
    else if (k == "company") ccols.push_back(h);
  }
  j["name_cols"] = ncols;
  j["company_cols"] = ccols;
  return j;
}

// csv は1件・xlsx はシートごとに雛形を出す（人は不要シート行を削除・列を確認して編集）。
std::vector<json> table_skeletons(const std::string& path) {
  std::vector<json> out;
  const std::string e = ext_of(path);
  const std::string b = basename_of(path);
  try {
    if (e == "csv") {
      const auto rows = extractors::read_csv_rows(path);
      const std::size_t hi = extractors::detect_header_row(rows, {});
      const std::vector<std::string> headers = hi < rows.size() ? rows[hi] : std::vector<std::string>{};
      out.push_back(skeleton_entry(b, "", headers, static_cast<int>(hi) + 1));
    } else if (e == "xlsx") {
      const auto shared = ooxml::read_shared_strings(path);
      for (const auto& ns : ooxml::sheets_in_order(path)) {
        const auto rows = ooxml::sheet_rows(ooxml::zip_read(path, ns.second), shared);
        if (rows.empty()) continue;
        const std::size_t hi = extractors::detect_header_row(rows, {});
        const std::vector<std::string> headers = hi < rows.size() ? rows[hi] : std::vector<std::string>{};
        out.push_back(skeleton_entry(b, ns.first, headers, static_cast<int>(hi) + 1));
      }
    }
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "warning: 表の見出し取得に失敗: %s (%s)\n", b.c_str(), ex.what());
  }
  return out;
}

std::vector<step5::FileResult> ingest_files(const std::vector<std::string>& paths,
                                            const std::map<std::string, TableSpec>& specs) {
  std::vector<step5::FileResult> files;
  for (const auto& p : paths) {
    const std::string b = basename_of(p);
    const std::string e = ext_of(p);
    auto it = specs.find(b);
    step5::FileResult fr;
    if (it != specs.end() && (e == "csv" || e == "xlsx")) fr = ingest_table(p, it->second);
    else fr = ingest(p);
    if (fr.kind == "skipped")
      std::fprintf(stderr, "warning: スキップ: %s%s%s\n", b.c_str(),
                   fr.error.empty() ? "" : " — ", fr.error.c_str());
    else if (!fr.error.empty())
      // 一部だけ読めなかった場合（.eml でヘッダは取れたが本文の文字コードが不明、等）。
      // 黙っていると「PII が無かった」と区別が付かない。
      std::fprintf(stderr, "warning: %s — %s\n", b.c_str(), fr.error.c_str());
    // **元文書にトークン形の文字列が入っていたら知らせる。** 復元（reverse）は単純置換なので、
    // 同じ綴りが元からあると、そこにも実名が差し込まれる。マスクは止めないが黙ってもいない。
    if (!fr.text.empty()) {
      const auto collide = tokenizer::existing_placeholders(fr.text);
      if (!collide.empty()) {
        std::fprintf(stderr,
                     "warning: %s: 本文にトークンと同じ形の文字列があります（復元時に実名が"
                     "差し込まれます）: ",
                     b.c_str());
        for (std::size_t i = 0; i < collide.size() && i < 5; ++i)
          std::fprintf(stderr, "%s%s", i ? " / " : "", collide[i].c_str());
        std::fprintf(stderr, "\n");
      }
    }
    // 添付の**中身は展開しない**（設計判断・docs/cli.md）。黙っていると「添付も処理された」と
    // 誤解されるので必ず知らせる。添付を対象にしたい利用者は自分で保存して個別に渡す。
    if (!fr.attachments.empty()) {
      std::fprintf(stderr, "warning: %s: 添付 %zu 件は中身を処理していません（ファイル名のみ対象）\n",
                   b.c_str(), fr.attachments.size());
      for (const auto& n : fr.attachments) std::fprintf(stderr, "           ・%s\n", n.c_str());
    }
    files.push_back(std::move(fr));
  }
  return files;
}

// ---------------------------------------------------------------- detection
// per-doc に extract_candidates し「無空白キー×種別」で集約する。
// appcore::Core::extract の集約と揃える（挙動を変えないこと）。
std::vector<step2::Candidate> detect_candidates(Engine& eng,
                                                const std::vector<step5::FileResult>& files) {
  eng.load_ner();
  eng.load_sudachi();
  struct Agg { step2::Candidate cand; int best; };
  std::vector<Agg> agg;
  std::map<std::pair<std::string, std::string>, std::size_t> aidx;
  // 検知に掛けるテキスト: 各ファイルの本文 ＋ **ファイル名**。
  // bundle_blocks は【ファイル名】ブロックと複数ファイル時の【source】見出しで
  // ファイル名を出力に載せるので、ここで候補にしないと
  // 「社員名簿_山田太郎_確認用.csv」の氏名がマスクされないまま出ていく。
  std::string names;  // targets が指すので寿命をループの外に置く
  {
    std::set<std::string> seen;
    for (const auto& fr : files)
      if (!fr.source.empty() && seen.insert(fr.source).second) names += fr.source + "\n";
  }
  // 本文はコピーせず参照で回す（PDF 等で数MBになるため）
  std::vector<std::pair<std::string, const std::string*>> targets;  // (表示名, テキスト)
  for (const auto& fr : files)
    if (!fr.text.empty() && fr.kind != "skipped") targets.emplace_back(fr.source, &fr.text);
  if (!names.empty()) targets.emplace_back("（ファイル名）", &names);

  for (const auto& [label, text] : targets) {
    std::vector<step2::Candidate> cands;
    try {
      cands = step2::extract_candidates(*eng.patterns, *eng.sd, *eng.ner, *text);
    } catch (const std::exception& ex) {
      // 1本の失敗で全体を落とさない（本文は出さない＝生テキストを漏らさない）
      std::fprintf(stderr, "warning: 検知に失敗: %s — %s\n", label.c_str(), ex.what());
      continue;
    }
    for (const auto& c : cands) {
      const auto key = std::make_pair(step2::strip_all_ws(*eng.patterns, c.text), c.entity_type);
      auto it = aidx.find(key);
      if (it == aidx.end()) {
        aidx[key] = agg.size();
        agg.push_back({c, c.count});
      } else {
        auto& a = agg[it->second];
        a.cand.count += c.count;
        if (c.count > a.best ||
            (c.count == a.best && utf8::char_len(c.text) < utf8::char_len(a.cand.text))) {
          a.cand.text = c.text;
          a.best = c.count;
        }
      }
    }
  }
  std::map<std::string, int> torder;
  for (std::size_t i = 0; i < step2::CANDIDATE_ENTITY_TYPES.size(); ++i)
    torder[step2::CANDIDATE_ENTITY_TYPES[i]] = static_cast<int>(i);
  std::vector<step2::Candidate> out;
  for (auto& a : agg) out.push_back(std::move(a.cand));
  std::sort(out.begin(), out.end(), [&](const step2::Candidate& x, const step2::Candidate& y) {
    const int tx = torder.count(x.entity_type) ? torder[x.entity_type] : 99;
    const int ty = torder.count(y.entity_type) ? torder[y.entity_type] : 99;
    if (tx != ty) return tx < ty;
    if (x.count != y.count) return x.count > y.count;
    return x.text < y.text;
  });
  return out;
}

// ---------------------------------------------------------------- JSONL i/o
void write_candidates_jsonl(std::ostream& out, const std::vector<step2::Candidate>& cands) {
  for (const auto& c : cands) {
    json j = {{"type", c.entity_type}, {"text", c.text}, {"count", c.count}};
    out << j.dump() << "\n";
  }
}

std::vector<tokenizer::ConfirmedTerm> read_candidates_jsonl(const std::string& path) {
  const std::string body = fileio::read_all(path);
  if (body.empty() && !file_exists(path))
    throw std::runtime_error("候補ファイルが読めません: " + path);
  std::vector<tokenizer::ConfirmedTerm> out;
  std::istringstream in(body);
  std::string line;
  std::size_t ln = 0;
  while (std::getline(in, line)) {
    ++ln;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::string t = line;
    // 先頭空白を除いて空行・# コメントをスキップ
    std::size_t s = t.find_first_not_of(" \t");
    if (s == std::string::npos) continue;
    if (t[s] == '#') continue;
    try {
      const json j = json::parse(t);
      const std::string type = j.value("type", std::string());
      const std::string text = j.value("text", std::string());
      if (type.empty() || text.empty()) continue;
      out.push_back({text, type});
    } catch (const std::exception& ex) {
      throw std::runtime_error("候補JSONL " + std::to_string(ln) + " 行目を解釈できません: " + ex.what());
    }
  }
  return out;
}

// 対応表の読み書きは mapping_io.hpp（GUI と共有）。ここはファイル入出力の薄い層だけ。
// 返り: value -> token（load_mapping が要求する並び）
std::vector<mapping_io::Entry> read_mapping_file(const std::string& path,
                                                 const std::string& passphrase_file) {
  const std::string body = fileio::read_all(path);
  if (body.empty() && !file_exists(path))
    throw std::runtime_error("対応表が読めません: " + path);
  if (!mapping_io::is_encrypted(body)) return mapping_io::parse(body);

  std::string pass = passphrase_file.empty() ? prompt_passphrase("対応表のパスフレーズ: ")
                                             : read_passphrase_from_file(passphrase_file);
  try {
    auto out = mapping_io::parse(body, pass);
    wipe(pass);
    return out;
  } catch (...) {
    wipe(pass);
    throw;
  }
}

// ---------------------------------------------------------------- output sink
// -o 指定ならファイル、無ければ stdout。
struct OutSink {
  std::ofstream file;
  std::ostream* os = &std::cout;
  explicit OutSink(const std::string& path) {
    if (!path.empty()) {
      // fileio::open_write を通す（ナローパスだと日本語の出力先を開けない）
      file = fileio::open_write(path);
      if (!file) throw std::runtime_error("出力を開けません: " + path);
      os = &file;
    }
  }
  std::ostream& stream() { return *os; }
};

// ---------------------------------------------------------------- arg parsing
struct Args {
  std::string sub;
  std::vector<std::string> files;
  std::string out, candidates, mapping, input, data;
  bool reversible = false;
  // 対応表のパスフレーズ保護（docs/mapping-encryption.md）。既定はオフ。
  bool encrypt_mapping = false;   // --encrypt-mapping
  std::string passphrase_file;    // --passphrase-file（無ければ端末から読む）
  // 表オプション（Phase B）
  std::string tables;          // --tables tables.jsonl（複数ファイル/シートの列指定）
  std::string tables_out;      // --tables-out（detect が csv/xlsx の列雛形を書く先）
  bool table = false;          // --table（単一表の簡易指定・入力の csv/xlsx に適用）
  int header_row = 0;          // --header-row N（1始まり・0=自動）
  std::string sheet;           // --sheet NAME（xlsx）
  std::vector<std::string> name_cols, company_cols;  // --name-cols / --company-cols
  // sanitize-tree（書き戻し）
  std::string backup;          // --backup DIR（省略時は <dir>_backup_<日時> を隣に作る）
  bool no_backup = false;      // --no-backup
  std::string report;          // --report F（省略時はバックアップ先の report.jsonl）
  bool resume = false;         // --resume（report で ok 済みのファイルを飛ばす）
  bool dry_run = false;        // --dry-run（書かずに件数だけ）
  bool keep_mtime = false;     // --keep-mtime（更新日時を元に戻す）
  std::vector<std::string> include;  // --include ext,ext（既定は対応形式すべて）
};

std::vector<std::string> split_commas(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
    else cur += c;
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

[[noreturn]] void die(const std::string& msg) {
  std::fprintf(stderr, "error: %s\n", msg.c_str());
  std::exit(2);
}

Args parse_args(int argc, char** argv) {
  Args a;
  if (argc < 2) die("サブコマンドが必要です（detect | mask | restore | sanitize-tree）");
  a.sub = argv[1];
  auto need = [&](int& i) -> std::string {
    if (i + 1 >= argc) die(std::string(argv[i]) + " に値が必要です");
    return argv[++i];
  };
  for (int i = 2; i < argc; ++i) {
    std::string t = argv[i];
    if (t == "-o" || t == "--output") a.out = need(i);
    else if (t == "--candidates" || t == "-c") a.candidates = need(i);
    else if (t == "--mapping" || t == "-m") a.mapping = need(i);
    else if (t == "--input" || t == "-i") a.input = need(i);
    else if (t == "--data") a.data = need(i);
    else if (t == "--reversible") a.reversible = true;
    else if (t == "--encrypt-mapping") a.encrypt_mapping = true;
    else if (t == "--passphrase-file") a.passphrase_file = need(i);
    else if (t == "--tables") a.tables = need(i);
    else if (t == "--tables-out") a.tables_out = need(i);
    else if (t == "--table") a.table = true;
    else if (t == "--sheet") a.sheet = need(i);
    else if (t == "--header-row") a.header_row = numparse::to_int(need(i), 0);
    else if (t == "--name-cols") a.name_cols = split_commas(need(i));
    else if (t == "--company-cols") a.company_cols = split_commas(need(i));
    else if (t == "--backup") a.backup = need(i);
    else if (t == "--no-backup") a.no_backup = true;
    else if (t == "--report") a.report = need(i);
    else if (t == "--resume") a.resume = true;
    else if (t == "--dry-run") a.dry_run = true;
    else if (t == "--keep-mtime") a.keep_mtime = true;
    else if (t == "--include") a.include = split_commas(need(i));
    else if (!t.empty() && t[0] == '-') die("不明なオプション: " + t);
    else a.files.push_back(t);
  }
  return a;
}

// Args から表指定マップを組む（--tables 優先・--table フラグは csv/xlsx 入力に一律適用）
std::map<std::string, TableSpec> build_table_specs(const Args& a) {
  std::map<std::string, TableSpec> specs;
  if (!a.tables.empty()) specs = read_tables_jsonl(a.tables);
  if (a.table) {
    TableSpec ts;
    ts.sheet = a.sheet;
    ts.header_row = a.header_row;
    ts.name_cols = a.name_cols;
    ts.company_cols = a.company_cols;
    for (const auto& p : a.files) {
      const std::string e = ext_of(p);
      if (e == "csv" || e == "xlsx") {
        const std::string b = basename_of(p);
        if (!specs.count(b)) specs[b] = ts;  // --tables があればそちらを優先
      }
    }
  }
  return specs;
}

// ---------------------------------------------------------------- subcommands
int cmd_detect(const Args& a) {
  if (a.files.empty()) die("detect: 対象ファイルを指定してください");
  // prose（NER候補）と 表 csv/xlsx（列雛形）に分ける
  std::vector<std::string> prose_files, table_files;
  for (const auto& p : a.files) {
    const std::string e = ext_of(p);
    if (e == "csv" || e == "xlsx") table_files.push_back(p);
    else prose_files.push_back(p);
  }

  // prose → 候補 JSONL（-o / stdout）
  if (!prose_files.empty()) {
    Engine eng(dataroot::resolve(a.data));
    auto files = ingest_files(prose_files, {});
    const auto cands = detect_candidates(eng, files);
    OutSink sink(a.out);
    write_candidates_jsonl(sink.stream(), cands);
    std::fprintf(stderr, "detect: 候補 %zu 件\n", cands.size());
  }

  // 表 → tables.jsonl 雛形（--tables-out）
  if (!table_files.empty()) {
    if (a.tables_out.empty()) {
      std::fprintf(stderr,
        "warning: csv/xlsx がありますが --tables-out 未指定のため表の列雛形を出力しません\n");
    } else {
      std::ofstream tf = fileio::open_write(a.tables_out);  // 日本語パス対応
      if (!tf) die("--tables-out を開けません: " + a.tables_out);
      std::size_t n = 0;
      for (const auto& p : table_files)
        for (const auto& j : table_skeletons(p)) {
          // 列を推測できないシート（フォーム等）はコメント行にする＝mask では無視される。
          // 同一ファイルの複数シートが basename キーで衝突するのも防ぐ（不要なら残す/消す）。
          const bool empty = j["name_cols"].empty() && j["company_cols"].empty();
          if (empty) tf << "# ";
          tf << j.dump() << "\n";
          ++n;
        }
      std::fprintf(stderr,
        "detect: 表の列雛形 %zu 件 → %s（不要なシート行は削除し、name_cols/company_cols を確認）\n",
        n, a.tables_out.c_str());
    }
  }
  return 0;
}

int cmd_mask(const Args& a) {
  if (a.files.empty()) die("mask: 対象ファイルを指定してください");
  Engine eng(dataroot::resolve(a.data));
  auto files = ingest_files(a.files, build_table_specs(a));

  std::vector<tokenizer::ConfirmedTerm> confirmed;
  if (!a.candidates.empty()) {
    confirmed = read_candidates_jsonl(a.candidates);  // 権威ファイル（モデル不要）
  } else {
    bool has_prose = false;  // 純表のみならモデルを積まない
    for (const auto& fr : files)
      if (!fr.has_table && fr.kind != "skipped" && !fr.text.empty()) { has_prose = true; break; }
    if (has_prose)
      for (const auto& c : detect_candidates(eng, files))  // ワンショット自動（全マスク）
        confirmed.push_back({c.text, c.entity_type});
  }

  eng.load_sudachi();
  tokenizer::Tokenizer tok(a.reversible);
  const std::string bundle = step5::bundle_blocks(tok, files, eng.sd.get());
  const std::string sanitized = tok.tokenize(bundle, confirmed, eng.sd.get());

  std::vector<std::string> raw;
  for (const auto& [v, t] : tok.mapping_ordered()) raw.push_back(v);
  const auto leaks = tokenizer::safety_gate(sanitized, raw);

  { OutSink sink(a.out); sink.stream() << sanitized; }

  if (a.reversible) {
    if (a.mapping.empty()) {
      std::fprintf(stderr, "warning: --reversible ですが --mapping が無いので対応表を書き出しません（復元不可）\n");
    } else {
      // --encrypt-mapping のときだけパスフレーズで保護する。既定は平文のまま
      // （version 1 なので、この機能を知らない旧ビルドでもそのまま読める）。
      std::string jsonl;
      if (a.encrypt_mapping) {
        std::string pass = a.passphrase_file.empty()
                               ? prompt_passphrase("対応表のパスフレーズ: ")
                               : read_passphrase_from_file(a.passphrase_file);
        // fail closed: 暗号化に失敗したら平文で書き出さず、何も書かずに落とす。
        try {
          jsonl = mapping_io::to_jsonl_encrypted(tok.mapping_ordered(), pass);
        } catch (...) {
          wipe(pass);
          throw;
        }
        wipe(pass);
      } else {
        jsonl = mapping_io::to_jsonl(tok.mapping_ordered());
      }
      // **対応表は 0600 で作る**（POSIX）。パスワードと同じ扱いだと説明している以上、
      // 既定の 0644 で他ユーザから読めるのは筋が通らない。日本語パス対応も兼ねる。
      std::ofstream mf = fileio::open_write_private(a.mapping);
      if (!mf) die("対応表を開けません: " + a.mapping);
      mf.write(jsonl.data(), static_cast<std::streamsize>(jsonl.size()));
      if (a.encrypt_mapping)
        std::fprintf(stderr,
                     "mask: 対応表をパスフレーズで保護しました。"
                     "このパスフレーズがないと、サニタイズした内容を元に戻せません。\n");
    }
  }

  if (!leaks.empty()) {
    std::fprintf(stderr, "error: 安全ゲート: 固有情報が残っています（%zu 件）:\n", leaks.size());
    for (const auto& s : leaks) std::fprintf(stderr, "  %s\n", s.c_str());
    return 3;
  }
  return 0;
}

int cmd_restore(const Args& a) {
  if (a.mapping.empty()) die("restore: --mapping が必要です");
  const auto value_token = read_mapping_file(a.mapping, a.passphrase_file);
  std::string text;
  if (!a.input.empty()) {
    text = fileio::read_all(a.input);
    if (text.empty() && !file_exists(a.input)) die("入力が読めません: " + a.input);
  } else {
    text = read_stream(std::cin);
  }
  tokenizer::Tokenizer tok;  // 可逆版
  tok.load_mapping(value_token);
  const std::string restored = tok.reverse(text);
  const auto left = tokenizer::find_unreplaced_tokens(restored);

  { OutSink sink(a.out); sink.stream() << restored; }

  if (!left.empty()) {
    std::fprintf(stderr, "warning: 未置換トークンが残っています（%zu 件）:\n", left.size());
    for (const auto& s : left) std::fprintf(stderr, "  %s\n", s.c_str());
  }
  return 0;
}

// ---------------------------------------------------------------- sanitize-tree（書き戻し）
// フォルダ配下を再帰的に辿り、1 件ずつ元の形式のまま上書きする。置換の本体は inplace.hpp。
// ここにあるのは巡回・検知（NER）・バックアップ・一時ファイル経由の置き換え・report だけ。
//
// 安全側の作法:
// - 一時ファイルに書いてから rename で置き換える（途中で落ちても元ファイルは壊れない）
// - 既定でバックアップを取る（消しすぎたときに戻せる唯一の手段）。要らない人だけ --no-backup
// - 安全ゲートに残ったファイルは**上書きしない**で report に記録する
// - report にはファイル名と件数だけ書き、残った値そのもの（生の PII）は stderr にだけ出す
namespace fs = std::filesystem;

// UTF-8 ⇔ fs::path。MSVC の fs::path(std::string) は ANSI(cp932) 解釈なのでワイド経由にする。
fs::path to_path(const std::string& u8) {
#ifdef _WIN32
  return fs::path(fileio::widen(u8));
#else
  return fs::path(u8);
#endif
}
std::string to_u8(const fs::path& p) {
#ifdef _WIN32
  return wide_to_utf8(p.wstring().c_str());
#else
  return p.string();
#endif
}

std::string timestamp_now() {
  const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &tm);
  return buf;
}

/// 拡張子 → 扱い。"" は対象外。
std::string tree_kind(const std::string& ext) {
  if (ext == "txt" || ext == "md") return "text";
  if (ext == "csv") return "csv";
  if (ext == "docx" || ext == "docm") return "docx";
  if (ext == "xlsx" || ext == "xlsm") return "xlsx";
  if (ext == "pptx" || ext == "pptm") return "pptx";
  if (ext == "pdf") return "pdf";
  if (ext == "msg" || ext == "eml") return "mail";
  return "";
}

struct TreeOutcome {
  std::string status;   // ok | dry-run | unchanged | pdf-text | unsupported | skipped | failed
  std::string kind;
  std::string reason;
  std::size_t values = 0, replacements = 0, leaks = 0;
  std::vector<std::string> warnings;
  std::string out;      // pdf → txt の出力先
};

/// 本文（ルビ注記ありとなし）とファイル名から確定語を作る。
/// ルビ「山田(やまだ)太郎」は NER には剥いだ形で見せるが、置換は原文に掛けるので、剥いだ形と
/// 原文の両方で検知しておく（原文側で「山田」「太郎」が別候補として出れば、そちらが当たる）。
/// extra は従来の抽出器（detect/mask と同じ読み方）のテキスト。OOXML は XML を直接読む構造
/// テキストと両方に NER を掛けて**和集合**を取る。NER は前後の文脈とチャンク境界で結果が
/// 揺れるので、読み方を 2 通りにすると取りこぼしが減る（過検出は許容する用途）。
std::vector<tokenizer::ConfirmedTerm> detect_terms(Engine& eng, const std::string& text, const std::string& basename,
                                                   const std::string& extra = "") {
  std::vector<step5::FileResult> files;
  step5::FileResult a;
  a.source = basename;
  a.kind = "text";
  a.text = utf8::repair(text);
  files.push_back(std::move(a));
  const std::string stripped = extractors::strip_ruby(files[0].text);
  if (stripped != files[0].text) {
    step5::FileResult b;
    b.kind = "text";
    b.text = stripped;
    files.push_back(std::move(b));
  }
  if (!extra.empty()) {
    step5::FileResult c;
    c.kind = "text";
    c.text = utf8::repair(extra);
    files.push_back(std::move(c));
  }
  std::vector<tokenizer::ConfirmedTerm> out;
  for (const auto& c : detect_candidates(eng, files)) out.push_back({c.text, c.entity_type});
  return out;
}

/// 一時ファイルに書いてから置き換える。失敗なら理由を返す（空なら成功）。
std::string replace_file(const fs::path& target, const std::string& bytes, bool keep_mtime) {
  std::error_code ec;
  fs::file_time_type mtime{};
  if (keep_mtime) mtime = fs::last_write_time(target, ec);
  const fs::path tmp = fs::path(target.native() + fs::path(".jppii-tmp").native());  // 同じフォルダに作る（rename を同一ボリュームに）
  if (!fileio::write_all(to_u8(tmp), bytes)) return "一時ファイルを書けません";
  fs::rename(tmp, target, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return "置き換えに失敗（読み取り専用か使用中）";
  }
  if (keep_mtime) fs::last_write_time(target, mtime, ec);
  return "";
}

/// バックアップへコピー（既にあれば残す＝最初の原本が真）。失敗なら理由。
std::string backup_file(const fs::path& src, const fs::path& root, const fs::path& backup_dir) {
  std::error_code ec;
  const fs::path rel = fs::relative(src, root, ec);
  if (ec) return "相対パスを求められません";
  const fs::path dst = backup_dir / rel;
  fs::create_directories(dst.parent_path(), ec);
  if (ec) return "バックアップ先を作れません";
  fs::copy_file(src, dst, fs::copy_options::skip_existing, ec);
  if (ec) return "バックアップに失敗: " + ec.message();
  return "";
}

TreeOutcome process_tree_file(Engine& eng, const Args& a, const fs::path& root, const fs::path& path,
                              const fs::path& backup_dir) {
  TreeOutcome o;
  const std::string u8 = to_u8(path);
  const std::string base = basename_of(u8);
  const std::string ext = ext_of(u8);
  o.kind = tree_kind(ext);
  if (o.kind == "mail") { o.status = "unsupported"; o.reason = "msg/eml は書き戻しに対応していません（必要なら保存した添付や本文を個別に処理）"; return o; }

  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  if (ec) { o.status = "failed"; o.reason = "サイズを取得できません"; return o; }
  if (size > 256u * 1024u * 1024u) { o.status = "skipped"; o.reason = "256 MiB を超えるファイルは対象外"; return o; }

  // ファイル名そのものに候補があれば知らせる（名前は変えない）
  try {
    eng.load_ner(); eng.load_sudachi();
    if (!step2::extract_candidates(*eng.patterns, *eng.sd, *eng.ner, base).empty())
      o.warnings.push_back("ファイル名に個人情報の候補があります（名前は変更していません）");
  } catch (...) {}

  inplace::Result res;
  inplace::Masker m;
  m.sd = eng.sd.get();
  std::string pdf_text;

  try {
    if (o.kind == "pdf") {
      pdf_text = utf8::repair(pdf::extract_pdf(u8));
      m.confirmed = detect_terms(eng, pdf_text, base);
      const std::string masked = m.apply(pdf_text);
      res.leaks = m.gate(masked, true);
      res.changed = true;
      res.bytes = masked;
    } else {
      const std::string bytes = fileio::read_all(u8);
      if (bytes.empty() && size > 0) { o.status = "failed"; o.reason = "読めません（使用中か権限なし）"; return o; }
      if (o.kind == "text") {
        std::string text;
        inplace::decode_text(bytes, text);
        m.confirmed = detect_terms(eng, text, base);
        res = inplace::rewrite_text(bytes, m);
      } else if (o.kind == "csv") {
        std::string text;
        inplace::decode_text(bytes, text);
        m.confirmed = detect_terms(eng, inplace::csv_detection_text(extractors::parse_csv(text)), base);
        res = inplace::rewrite_csv(bytes, m);
      } else {
        std::vector<inplace::ZipEntry> entries;
        std::string err;
        if (!inplace::zip_load(bytes, entries, err)) { o.status = "failed"; o.reason = err; return o; }
        // 従来の抽出器のテキスト（detect/mask と同じ読み方）も検知に掛ける
        std::string extra;
        try {
          if (o.kind == "docx") extra = ooxml::extract_docx(u8);
          else if (o.kind == "pptx") extra = ooxml::extract_pptx(u8);
          else if (o.kind == "xlsx") extra = ooxml::read_xlsx_prose(u8);
        } catch (...) {}
        m.confirmed = detect_terms(eng, inplace::detection_text(entries, o.kind), base, extra);
        res = inplace::rewrite_ooxml(entries, o.kind, m);
      }
    }
  } catch (const std::exception& ex) {
    o.status = "failed";
    o.reason = std::string("処理中に例外: ") + ex.what();
    return o;
  }

  if (std::getenv("JPPII_GATE_DEBUG")) {
    for (const auto& t : m.confirmed) std::fprintf(stderr, "    term: [%s] %s%s\n", t.text.c_str(), t.entity_type.c_str(), t.whole_word ? " (whole)" : "");
    for (const auto& [v, tok] : m.tok.mapping_ordered()) std::fprintf(stderr, "    map: [%s] -> %s\n", v.c_str(), tok.c_str());
  }
  o.values = m.tok.mapping_ordered().size();
  o.replacements = m.replacements;
  o.leaks = res.leaks.size();
  for (const auto& w : res.warnings) o.warnings.push_back(w);
  if (!res.error.empty()) { o.status = "failed"; o.reason = res.error; return o; }
  if (!res.leaks.empty()) {
    o.status = "failed";
    o.reason = "安全ゲート: 固有情報が残るため上書きしませんでした（" + std::to_string(res.leaks.size()) + " 件）";
    std::fprintf(stderr, "  残存 %s:", base.c_str());
    for (std::size_t i = 0; i < res.leaks.size() && i < 8; ++i) std::fprintf(stderr, " %s", res.leaks[i].c_str());
    std::fprintf(stderr, "\n");
    return o;
  }

  if (o.kind == "pdf") {
    const fs::path txt = fs::path(path.native() + fs::path(".txt").native());
    o.out = to_u8(txt);
    if (a.dry_run) { o.status = "dry-run"; return o; }
    if (!fileio::write_all(o.out, res.bytes)) { o.status = "failed"; o.reason = "テキストを書けません"; return o; }
    if (!a.no_backup) {
      const std::string b = backup_file(path, root, backup_dir);
      if (!b.empty()) { o.status = "failed"; o.reason = b; return o; }
      fs::remove(path, ec);
      if (ec) o.warnings.push_back("元の pdf を削除できませんでした");
    } else {
      o.warnings.push_back("元の pdf はそのまま残っています（--no-backup のため削除しない）");
    }
    o.status = "pdf-text";
    return o;
  }

  if (!res.changed) { o.status = "unchanged"; return o; }
  if (a.dry_run) { o.status = "dry-run"; return o; }
  if (!a.no_backup) {
    const std::string b = backup_file(path, root, backup_dir);
    if (!b.empty()) { o.status = "failed"; o.reason = b; return o; }
  }
  const std::string r = replace_file(path, res.bytes, a.keep_mtime);
  if (!r.empty()) { o.status = "failed"; o.reason = r; return o; }
  o.status = "ok";
  return o;
}

/// --resume 用: report で処理済み（ok / unchanged / pdf-text）のファイル。
std::set<std::string> done_in_report(const std::string& report_u8) {
  std::set<std::string> done;
  const std::string body = fileio::read_all(report_u8);
  std::istringstream in(body);
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    try {
      const json j = json::parse(line);
      const std::string st = j.value("status", std::string());
      if (st == "ok" || st == "unchanged" || st == "pdf-text") done.insert(j.value("file", std::string()));
    } catch (...) {}
  }
  return done;
}

bool path_within(const fs::path& p, const fs::path& dir) {
  std::error_code ec;
  const fs::path a = fs::weakly_canonical(p, ec), b = fs::weakly_canonical(dir, ec);
  auto ai = a.begin(), bi = b.begin();
  for (; bi != b.end(); ++ai, ++bi)
    if (ai == a.end() || *ai != *bi) return false;
  return true;
}

int cmd_tree(const Args& a) {
  if (a.files.empty()) die("sanitize-tree: 対象フォルダを指定してください");
  const fs::path root = to_path(a.files[0]);
  std::error_code ec;
  if (!fs::is_directory(root, ec)) die("フォルダではありません: " + a.files[0]);
  if (!a.backup.empty() && a.no_backup) die("--backup と --no-backup は同時に指定できません");

  // バックアップ先と report の既定: フォルダの隣
  const fs::path root_abs = fs::absolute(root, ec);
  const std::string stamp = timestamp_now();
  fs::path backup_dir;
  if (!a.no_backup)
    backup_dir = a.backup.empty() ? root_abs.parent_path() / to_path(to_u8(root_abs.filename()) + "_backup_" + stamp)
                                  : to_path(a.backup);
  fs::path report_path = a.report.empty()
      ? (!a.no_backup ? backup_dir / "report.jsonl"
                      : root_abs.parent_path() / to_path(to_u8(root_abs.filename()) + "_sanitize_report_" + stamp + ".jsonl"))
      : to_path(a.report);

  std::set<std::string> include;
  if (a.include.empty()) include = {"txt", "md", "csv", "docx", "docm", "xlsx", "xlsm", "pptx", "pptm", "pdf", "msg", "eml"};
  else for (auto e : a.include) { if (!e.empty() && e[0] == '.') e.erase(0, 1); include.insert(to_lower(e)); }

  // 先に一覧を作る（処理中にできるバックアップや report を拾わないため）。並びは決定的に
  std::vector<fs::path> targets;
  std::size_t ignored = 0;
  for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
    if (ec) { ec.clear(); continue; }
    const fs::path p = it->path();
    if (it->is_directory(ec)) {
      if ((!backup_dir.empty() && path_within(p, backup_dir))) it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(ec)) continue;
    if (!backup_dir.empty() && path_within(p, backup_dir)) continue;
    if (path_within(p, report_path) ) continue;
    const std::string u8 = to_u8(p);
    if (u8.size() > 10 && u8.compare(u8.size() - 10, 10, ".jppii-tmp") == 0) continue;
    if (!include.count(ext_of(u8))) { ++ignored; continue; }
    targets.push_back(p);
  }
  std::sort(targets.begin(), targets.end(), [](const fs::path& x, const fs::path& y) { return to_u8(x) < to_u8(y); });

  std::set<std::string> done;
  if (a.resume) done = done_in_report(to_u8(report_path));

  if (!a.dry_run) {
    if (!a.no_backup) { fs::create_directories(backup_dir, ec); if (ec) die("バックアップ先を作れません: " + to_u8(backup_dir)); }
    fs::create_directories(report_path.parent_path(), ec);
  }
  std::ofstream rep;
  if (!a.dry_run || !a.report.empty()) {
#ifdef _WIN32
    rep.open(report_path.wstring(), std::ios::binary | std::ios::app);
#else
    rep.open(report_path.string(), std::ios::binary | std::ios::app);
#endif
    if (!rep) die("report を開けません: " + to_u8(report_path));
  }

  std::fprintf(stderr, "sanitize-tree: %zu 件（対象外 %zu 件）%s\n", targets.size(), ignored, a.dry_run ? "  [dry-run]" : "");
  if (!a.no_backup) std::fprintf(stderr, "  バックアップ: %s\n", to_u8(backup_dir).c_str());
  std::fprintf(stderr, "  report: %s\n", to_u8(report_path).c_str());

  Engine eng(dataroot::resolve(a.data));
  eng.load_ner();
  eng.load_sudachi();

  std::map<std::string, std::size_t> tally;
  std::size_t n = 0;
  for (const auto& p : targets) {
    ++n;
    const std::string rel = to_u8(fs::relative(p, root, ec));
    if (done.count(rel)) { ++tally["resumed"]; continue; }
    const TreeOutcome o = process_tree_file(eng, a, root, p, backup_dir);
    ++tally[o.status];
    json j = {{"file", rel}, {"status", o.status}, {"kind", o.kind}, {"values", o.values},
              {"replacements", o.replacements}};
    if (o.leaks) j["leaks"] = o.leaks;
    if (!o.reason.empty()) j["reason"] = o.reason;
    if (!o.out.empty()) j["out"] = o.out;
    if (!o.warnings.empty()) j["warnings"] = o.warnings;
    if (rep) { rep << j.dump() << "\n"; rep.flush(); }
    std::fprintf(stderr, "[%zu/%zu] %-10s %s%s%s\n", n, targets.size(), o.status.c_str(), rel.c_str(),
                 o.reason.empty() ? "" : " — ", o.reason.c_str());
  }

  std::fprintf(stderr, "sanitize-tree: 完了");
  for (const auto& [k, v] : tally) std::fprintf(stderr, "  %s=%zu", k.c_str(), v);
  std::fprintf(stderr, "\n");
  return tally.count("failed") ? 3 : 0;
}

void print_usage() {
  std::fprintf(stderr,
    "jp-pii-sanitizer CLI\n"
    "  detect  <files...> [-o cand.jsonl] [--tables-out tables.jsonl] [--data DIR]\n"
    "  mask    <files...> [--candidates cand.jsonl] [--reversible --mapping map.jsonl]\n"
    "                     [-o out.txt] [--data DIR]\n"
    "  restore --mapping map.jsonl [-i in.txt] [-o out.txt]\n"
    "  sanitize-tree <dir> [--backup DIR | --no-backup] [--report F] [--resume]\n"
    "                      [--dry-run] [--keep-mtime] [--include txt,csv,docx,...] [--data DIR]\n"
    "                      フォルダ配下を再帰的に、1 件ずつ**上書き**する（不可逆・全マスク）。\n"
    "                      txt/md/csv/docx/xlsx/pptx(+docm/xlsm/pptm) は形式のまま、pdf は隣に\n"
    "                      <名前>.pdf.txt を書く。msg/eml は未対応として記録。既定でバックアップ\n"
    "                      を <dir>_backup_<日時> に取る。結果は report.jsonl（1 行 1 ファイル）。\n"
    "\n"
    "  対応表のパスフレーズ保護（既定はオフ）\n"
    "    --encrypt-mapping                    mask: 対応表を暗号化して書く\n"
    "    --passphrase-file F                  パスフレーズを F の 1 行目から読む\n"
    "                                         （省略時は端末から入力・エコーなし）\n"
    "\n"
    "  data tables (csv/xlsx): mask/detect も同じ 1 呼び出しで prose と対応表を共有\n"
    "    --tables tables.jsonl                per-file 列指定 {file,sheet,header_row,name_cols,company_cols}\n"
    "    --table --name-cols A,B --company-cols C [--header-row N] [--sheet NAME]\n"
    "                                         単一表の簡易指定（列は見出し名 or 1始まり番号）\n");
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  // Windows は argv を cp932 で渡す。日本語のシート名・列名（--sheet/--name-cols）が
  // UTF-8 の内部と一致しなくなるので、UTF-16 のコマンドラインから UTF-8 で作り直す。
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  std::vector<std::string> u8;
  std::vector<char*> u8ptr;
  if (wargv) {
    for (int i = 0; i < wargc; ++i) u8.push_back(wide_to_utf8(wargv[i]));
    LocalFree(wargv);
    for (auto& s : u8) u8ptr.push_back(s.data());
    argc = wargc;
    argv = u8ptr.data();
  }
#endif
  try {
    const Args a = parse_args(argc, argv);
    if (a.sub == "detect") return cmd_detect(a);
    if (a.sub == "mask") return cmd_mask(a);
    if (a.sub == "restore") return cmd_restore(a);
    if (a.sub == "sanitize-tree") return cmd_tree(a);
    if (a.sub == "-h" || a.sub == "--help" || a.sub == "help") { print_usage(); return 0; }
    std::fprintf(stderr, "error: 不明なサブコマンド: %s\n", a.sub.c_str());
    print_usage();
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
