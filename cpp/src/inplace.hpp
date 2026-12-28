// 書き戻し（in-place サニタイズ）。元ファイルの形式を保ったまま、中のテキストだけをマスクして
// 同じ場所に書き直す。CLI の `sanitize-tree` が使う（docs/cli.md「書き戻し」）。
//
// 方針:
// - 検知は従来どおり（NER 候補＋番号系の正規表現）。ここが受け取るのは確定語のリストと、
//   表の列指定（氏名・電話…の列はセル丸ごと）だけ。検知そのものは呼び出し側（CLI）。
// - 置換は「テキストノード単位 → 段落単位」の二段構え。Word は 1 つの名前を書式や校正の
//   都合で複数の run に割る（「山田」「太郎」）。ノード単位で残ったら、その段落だけ run を
//   1 本にまとめて置換する（段落内の部分的な書式は失う。過検出を許容する用途向け）。
// - xlsx の列指定の値は他のセルへ**語として**波及させ、弱い値（1 文字・短い数字）は
//   自分のセルでだけ伏せる。Excel アドインのヘルパーと同じ判断（tokenizer::is_weak_column_value）。
// - 最後に XML 全パートのテキストノードと属性に安全ゲートを掛け、残っていればそのファイルは
//   **書かない**（Result.leaks が空でない）。黙って半端な状態で上書きしないため。
//
// 扱わないもの（呼び出し側が記録する）: 画像・埋め込みオブジェクト・マクロの中身（バイナリ）、
// pdf（テキストに書き出す）、msg/eml（構造の再生成が重い）。
#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <iconv.h>
#include <cerrno>
#endif

#include "encoding.hpp"
#include "extractors.hpp"
#include "miniz.h"
#include "numparse.hpp"
#include "ooxml.hpp"
#include "pugixml.hpp"
#include "tokenizer.hpp"
#include "utf8.hpp"

namespace inplace {

// ------------------------------------------------------------------ 結果
struct Result {
  std::string bytes;                  // 書き戻す内容（changed のときだけ意味がある）
  bool changed = false;               // 元と違う内容になったか
  std::vector<std::string> leaks;     // 安全ゲートに残った値（空なら合格）。**生の値**なので report には書かない
  std::vector<std::string> warnings;  // 「埋め込みあり」「UTF-8 で書き戻した」等
  std::string error;                  // 解釈できない等。空なら成功
};

// ------------------------------------------------------------------ Masker
/// 1 ファイル分の置換状態。不可逆トークン（[人名1] 形式）、確定語、列指定の値を持つ。
struct Masker {
  Masker() = default;
  explicit Masker(std::vector<tokenizer::ConfirmedTerm> terms) : confirmed(std::move(terms)) {}
  Masker(const Masker&) = delete;  // Tokenizer（PCRE2 のハンドル持ち）がコピーできない
  Masker& operator=(const Masker&) = delete;

  tokenizer::Tokenizer tok{false};                  // 不可逆（対応表は書かない）
  std::vector<tokenizer::ConfirmedTerm> confirmed;  // NER 候補 ＋ 列指定の強い値（whole_word）
  std::set<std::string> strong, weak;               // 列指定の値（ゲート: strong=語境界, weak=検査しない）
  sudachi::Analyzer* sd = nullptr;                  // フリガナの名寄せ用（無くても動く）
  std::size_t replacements = 0;                     // 置換した箇所の数（概算: トークンの増分）

  static std::size_t count_placeholders(const std::string& s) {
    static const re::Regex ph{tokenizer::any_placeholder_pattern()};
    return ph.finditer(s).size();
  }
  static bool is_placeholder(const std::string& s) {
    static const re::Regex whole{"^(?:" + tokenizer::any_placeholder_pattern() + ")$"};
    return !whole.finditer(s).empty();
  }

  /// 確定語＋番号系でテキストをマスクする。count=false は「変わるか見るだけ」（件数に入れない）。
  std::string apply(const std::string& s, bool count = true) {
    if (s.empty()) return s;
    std::string out = tok.tokenize(s, confirmed, sd);
    if (count && out != s) {
      const std::size_t a = count_placeholders(out), b = count_placeholders(s);
      replacements += a > b ? a - b : 1;
    }
    return out;
  }

  /// 列指定の値を登録する（適用の**前**に全セル分を済ませる。強い値は他のセルへ波及させるので、
  /// 途中で足すと先に処理したセルと後のセルで結果が変わる）。
  void register_whole(const std::string& cell, const std::string& kind) {
    const std::string v = utf8::trim(cell);
    if (v.empty() || is_placeholder(v)) return;
    if (strong.count(v) || weak.count(v)) return;
    if (tokenizer::is_weak_column_value(v)) {
      weak.insert(v);
    } else {
      strong.insert(v);
      confirmed.push_back({v, kind, true});
    }
  }

  /// 列指定のセル: 前後の空白を残して値をトークンに置き換える。
  std::string whole(const std::string& cell, const std::string& kind) {
    const std::string v = utf8::trim(cell);
    if (v.empty() || is_placeholder(v)) return cell;
    const auto pit = tokenizer::TOKEN_PREFIX.find(kind);
    const std::string token = tok.assign(v, pit != tokenizer::TOKEN_PREFIX.end() ? pit->second : "MASKED");
    ++replacements;
    const auto b = cell.find(v);  // 空白を剥いだ値は原文に必ずある
    return cell.substr(0, b) + token + cell.substr(b + v.size());
  }

  /// 対応表の値が text に残っていないか。強い列値は語境界つき、弱い値は検査しない、
  /// それ以外（確定語・番号系）は部分一致。regex_too なら番号系の正規表現の残りも見る
  /// （XML の属性には掛けない: rsid 等の 16 進や日付が電話に見えることがある）。
  /// attr=true のときは短いラテン文字の値（"ON"・"A1" 等）を外す——属性値（rsid・スタイル ID）
  /// に偶然含まれて鳴るため。本文のテキストでは外さない。
  std::vector<std::string> gate(const std::string& text, bool regex_too, bool attr = false) const {
    std::vector<std::string> loose, bounded;
    for (const auto& [v, t] : tok.mapping_ordered()) {
      if (weak.count(v)) continue;
      if (attr && short_latin(v)) continue;
      (strong.count(v) ? bounded : loose).push_back(v);
    }
    std::vector<std::string> leaks = regex_too ? tokenizer::safety_gate(text, loose) : raw_leaks(text, loose);
    for (const auto& v : tokenizer::safety_gate_whole(text, bounded)) leaks.push_back(v);
    return leaks;
  }

 private:
  static bool short_latin(const std::string& v) {
    if (v.size() >= 4) return false;
    for (unsigned char c : v)
      if (c >= 0x80) return false;
    return true;
  }
  /// safety_gate の「値の部分一致」だけ（正規表現なし）。
  static std::vector<std::string> raw_leaks(const std::string& text, const std::vector<std::string>& values) {
    static const re::Regex ph{tokenizer::any_placeholder_pattern()};
    std::vector<std::pair<std::size_t, std::size_t>> prot;
    for (const auto& m : ph.finditer(text)) prot.emplace_back(m.begin, m.end);
    const auto inside = [&](std::size_t b, std::size_t e) {
      for (const auto& p : prot)
        if (b >= p.first && e <= p.second) return true;
      return false;
    };
    std::vector<std::string> leaks;
    for (const auto& v : values) {
      if (v.empty()) continue;
      for (std::size_t pos = 0, p; (p = text.find(v, pos)) != std::string::npos; pos = p + v.size())
        if (!inside(p, p + v.size())) { leaks.push_back(v); break; }
    }
    return leaks;
  }
};

// ------------------------------------------------------------------ ZIP（メモリ上）
// miniz のファイル API は narrow パス（Windows では cp932 解釈）なので、ZIP は丸ごと
// メモリで扱う。OOXML は XML の集まりで実務文書なら高々数十 MB。
struct ZipEntry {
  std::string name;
  std::string data;
  bool is_dir = false;
};

inline constexpr std::size_t MAX_ZIP_TOTAL = 1024u * 1024u * 1024u;  // 展開合計 1 GiB（zip bomb 対策）

inline bool zip_load(const std::string& bytes, std::vector<ZipEntry>& out, std::string& err) {
  mz_zip_archive zip{};
  if (!mz_zip_reader_init_mem(&zip, bytes.data(), bytes.size(), 0)) { err = "ZIP として開けません"; return false; }
  std::size_t total = 0;
  const mz_uint n = mz_zip_reader_get_num_files(&zip);
  for (mz_uint i = 0; i < n; ++i) {
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&zip, i, &st)) { mz_zip_reader_end(&zip); err = "ZIP の目録が読めません"; return false; }
    ZipEntry e;
    e.name = st.m_filename;
    e.is_dir = mz_zip_reader_is_file_a_directory(&zip, i) != 0;
    if (!e.is_dir) {
      if (st.m_uncomp_size > ooxml::MAX_ENTRY_BYTES || (total += static_cast<std::size_t>(st.m_uncomp_size)) > MAX_ZIP_TOTAL) {
        mz_zip_reader_end(&zip);
        err = "ZIP の展開サイズが上限を超えます";
        return false;
      }
      std::size_t sz = 0;
      void* p = mz_zip_reader_extract_to_heap(&zip, i, &sz, 0);
      if (!p) { mz_zip_reader_end(&zip); err = "ZIP のエントリを展開できません: " + e.name; return false; }
      e.data.assign(static_cast<char*>(p), sz);
      mz_free(p);
    }
    out.push_back(std::move(e));
  }
  mz_zip_reader_end(&zip);
  return true;
}

// ZIP の書き出しは自前（ローカルヘッダ＋中央ディレクトリ、ZIP64 なし）。
// miniz の mz_zip_writer_add_mem はサイズが分かっていても汎用フラグの bit 3（データ記述子あり）
// を立てる。Word と PowerPoint はこれを「壊れたファイル」と判定する（Excel は寛容）。
// miniz は git 管理外（取得スクリプトで配置）なのでパッチではなく書き手を持つ。圧縮は miniz の
// 生 deflate（tdefl）、CRC は mz_crc32 を使う。
namespace zipw {
inline void put16(std::string& s, unsigned v) { s += static_cast<char>(v & 0xFF); s += static_cast<char>((v >> 8) & 0xFF); }
inline void put32(std::string& s, unsigned long v) { put16(s, static_cast<unsigned>(v & 0xFFFF)); put16(s, static_cast<unsigned>((v >> 16) & 0xFFFF)); }
}  // namespace zipw

inline bool zip_build(const std::vector<ZipEntry>& entries, std::string& out, std::string& err) {
  out.clear();
  std::string central;
  unsigned count = 0;
  for (const auto& e : entries) {
    std::string name = e.name;
    if (e.is_dir && (name.empty() || name.back() != '/')) name += '/';
    if (name.size() > 0xFFFF) { err = "ZIP のエントリ名が長すぎます"; return false; }
    const std::string& raw = e.is_dir ? std::string() : e.data;
    if (raw.size() >= 0xFFFFFFFFul) { err = "ZIP のエントリが 4 GiB を超えます: " + name; return false; }

    // 圧縮（小さくならなければ無圧縮で格納）
    std::string comp;
    unsigned method = 0;
    if (!raw.empty()) {
      std::size_t clen = 0;
      void* p = tdefl_compress_mem_to_heap(raw.data(), raw.size(), &clen, TDEFL_DEFAULT_MAX_PROBES);  // zlib ヘッダ無し＝生 deflate
      if (p) {
        if (clen < raw.size()) { comp.assign(static_cast<char*>(p), clen); method = 8; }
        mz_free(p);
      }
    }
    const std::string& payload = method == 8 ? comp : raw;
    const unsigned long crc = raw.empty() ? 0 : mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(raw.data()), raw.size());
    const unsigned long local_ofs = static_cast<unsigned long>(out.size());
    if (out.size() + payload.size() + 30 + name.size() >= 0xFFFFFFFFul) { err = "ZIP が 4 GiB を超えます"; return false; }

    // ローカルヘッダ: フラグは UTF-8 名（bit 11）だけ。bit 3 は立てない。日時は固定（内容に意味を持たせない）
    zipw::put32(out, 0x04034b50);
    zipw::put16(out, 20);            // version needed
    zipw::put16(out, 0x0800);        // flags: UTF-8 filename
    zipw::put16(out, method);
    zipw::put16(out, 0);             // mod time
    zipw::put16(out, 0x21);          // mod date (1980-01-01)
    zipw::put32(out, crc);
    zipw::put32(out, payload.size());
    zipw::put32(out, raw.size());
    zipw::put16(out, static_cast<unsigned>(name.size()));
    zipw::put16(out, 0);             // extra
    out += name;
    out += payload;

    // 中央ディレクトリの項目
    zipw::put32(central, 0x02014b50);
    zipw::put16(central, 20);        // version made by
    zipw::put16(central, 20);        // version needed
    zipw::put16(central, 0x0800);
    zipw::put16(central, method);
    zipw::put16(central, 0);
    zipw::put16(central, 0x21);
    zipw::put32(central, crc);
    zipw::put32(central, payload.size());
    zipw::put32(central, raw.size());
    zipw::put16(central, static_cast<unsigned>(name.size()));
    zipw::put16(central, 0);         // extra
    zipw::put16(central, 0);         // comment
    zipw::put16(central, 0);         // disk
    zipw::put16(central, 0);         // internal attrs
    zipw::put32(central, e.is_dir ? 0x10 : 0);  // external attrs（MS-DOS ディレクトリ属性）
    zipw::put32(central, local_ofs);
    central += name;
    ++count;
  }
  if (count > 0xFFFF) { err = "ZIP のエントリ数が多すぎます"; return false; }
  const unsigned long cd_ofs = static_cast<unsigned long>(out.size());
  out += central;
  // 終端レコード
  zipw::put32(out, 0x06054b50);
  zipw::put16(out, 0); zipw::put16(out, 0);
  zipw::put16(out, count); zipw::put16(out, count);
  zipw::put32(out, central.size());
  zipw::put32(out, cd_ofs);
  zipw::put16(out, 0);
  return true;
}

inline ZipEntry* find_entry(std::vector<ZipEntry>& es, const std::string& name) {
  for (auto& e : es)
    if (e.name == name) return &e;
  return nullptr;
}
inline const ZipEntry* find_entry(const std::vector<ZipEntry>& es, const std::string& name) {
  for (const auto& e : es)
    if (e.name == name) return &e;
  return nullptr;
}

// ------------------------------------------------------------------ XML の共通部品
inline std::string local_name(const char* n) {
  const char* c = std::strrchr(n, ':');
  return c ? c + 1 : n;
}
inline std::string prefix_of(const char* n) {  // "x:c" → "x:"、"c" → ""
  const char* c = std::strrchr(n, ':');
  return c ? std::string(n, static_cast<std::size_t>(c - n + 1)) : std::string();
}

/// **parse_eol と parse_wconv_attribute は使わない。** 既定の pugixml は改行を正規化し、属性内の
/// 空白を潰す。元のバイト列をなるべく変えないため、エンティティの復号と空白だけの PCDATA の
/// 保持（`<w:t xml:space="preserve"> </w:t>` の 1 文字の空白）に絞る。
inline constexpr unsigned XML_FLAGS = pugi::parse_cdata | pugi::parse_escapes | pugi::parse_ws_pcdata |
                                      pugi::parse_declaration | pugi::parse_doctype | pugi::parse_pi |
                                      pugi::parse_comments;

inline std::string serialize(const pugi::xml_document& doc) {
  std::ostringstream ss;
  doc.save(ss, "", pugi::format_raw, pugi::encoding_utf8);
  return ss.str();
}

inline bool ws_only(const char* s) {
  for (; *s; ++s)
    if (*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') return false;
  return true;
}
inline bool has_edge_space(const std::string& s) {
  return !s.empty() && (s.front() == ' ' || s.back() == ' ' || s.front() == '\t' || s.back() == '\t');
}

/// テキストノード（PCDATA/CDATA）と、その親要素。
struct TextRef {
  pugi::xml_node pc;
  pugi::xml_node elem;
};

/// 段落相当のまとまり（docx w:p / pptx a:p / xlsx si・is / 脅威コメント text）。
/// 段落に属さないテキストノードは 1 つで 1 グループ。
struct TextGroup {
  std::vector<TextRef> refs;
  pugi::xml_node root;  // 段落要素（単独グループなら空）
};

inline bool is_group_root(const std::string& ln) { return ln == "p" || ln == "si" || ln == "is" || ln == "text"; }

/// 文書内のテキストノードを段落ごとに集める（文書順）。
/// - `rPh`（xlsx のふりがな）の下は**集めない**。読みは本文が変わるときに丸ごと落とす。
/// - `rt`（Word のルビの読み）の下は段落に混ぜず単独にする。読みと本文を連結すると
///   「やまだ山田たろう太郎」のように交互に並び、名前が連続しなくなるため。
inline void collect_groups(const pugi::xml_node& node, std::vector<TextGroup>& groups,
                           std::map<const void*, std::size_t>& index) {
  for (pugi::xml_node ch = node.first_child(); ch; ch = ch.next_sibling()) {
    const auto t = ch.type();
    if (t == pugi::node_element) {
      if (local_name(ch.name()) == "rPh") continue;  // ふりがなは対象外（変わるときに削る）
      collect_groups(ch, groups, index);
    } else if (t == pugi::node_pcdata || t == pugi::node_cdata) {
      if (ws_only(ch.value())) continue;
      // 最も近い段落要素を探す。途中に rt があれば単独。
      pugi::xml_node root;
      bool solo = false;
      for (pugi::xml_node a = node; a && a.type() == pugi::node_element; a = a.parent()) {
        const std::string ln = local_name(a.name());
        if (ln == "rt") { solo = true; break; }
        if (is_group_root(ln)) { root = a; break; }
      }
      if (solo || !root) {
        groups.push_back({{{ch, node}}, pugi::xml_node()});
        continue;
      }
      auto it = index.find(root.internal_object());
      if (it == index.end()) {
        index[root.internal_object()] = groups.size();
        groups.push_back({{{ch, node}}, root});
      } else {
        groups[it->second].refs.push_back({ch, node});
      }
    }
  }
}

inline std::vector<TextGroup> text_groups(const pugi::xml_document& doc) {
  std::vector<TextGroup> groups;
  std::map<const void*, std::size_t> index;
  collect_groups(doc, groups, index);
  return groups;
}

inline std::string joined_text(const TextGroup& g) {
  std::string s;
  for (const auto& r : g.refs) s += r.pc.value();
  return s;
}

/// 値そのものが人名の要素（文書プロパティの作成者など）。本文の候補には出ないので丸ごと伏せる。
inline const char* whole_kind_for_element(const std::string& ln) {
  if (ln == "creator" || ln == "lastModifiedBy" || ln == "author" || ln == "Manager") return "PERSON";
  if (ln == "Company") return "ORGANIZATION";
  return nullptr;
}
/// 値そのものが人名の属性（変更履歴・コメントの著者、脅威コメントの表示名）。
inline bool is_whole_person_attr(const std::string& ln, const std::string& parent_ln) {
  if (ln == "author" || ln == "displayName" || ln == "userId") return true;
  if (ln == "name" && (parent_ln == "cmAuthor" || parent_ln == "author" || parent_ln == "person")) return true;
  return false;
}
/// 確定語で置換を掛ける属性（名前・代替テキスト・ハイパーリンクの表示・ピボットの文字列値）。
inline bool is_apply_attr(const std::string& ln, const std::string& parent_ln, const std::string& value) {
  if (ln == "name" || ln == "descr" || ln == "title" || ln == "display" || ln == "tooltip") return true;
  if (ln == "Target") return value.rfind("mailto:", 0) == 0;
  if (ln == "v") return parent_ln == "s";  // pivotCache の <s v="..."/>
  return false;
}

/// 文書内の全要素（文書順）。
inline std::vector<pugi::xml_node> all_elements(const pugi::xml_document& doc) {
  std::vector<pugi::xml_node> elems;
  for (pugi::xml_node n = doc.first_child(); n; ) {
    if (n.type() == pugi::node_element) elems.push_back(n);
    // 深さ優先の次ノード
    if (n.first_child()) n = n.first_child();
    else {
      while (n && !n.next_sibling()) n = n.parent();
      if (n) n = n.next_sibling();
    }
  }
  return elems;
}

/// 丸ごと伏せる値（文書プロパティの作成者・会社、変更履歴やコメントの著者）を確定語に登録する。
/// 置換の**前**に全パート分を済ませる: 「会社: PptxGenJS」のように同じ値が本文や件名にも
/// 出ることがあり、確定語に無いとそこだけ残って安全ゲートに落ちる。
inline void register_whole_values(const pugi::xml_document& doc, Masker& m) {
  for (const auto& e : all_elements(doc)) {
    const std::string eln = local_name(e.name());
    if (const char* k = whole_kind_for_element(eln)) {
      // 子がテキスト 1 つだけの要素に限る（Manager 等に子要素が入る形式は無い）
      pugi::xml_node t = e.first_child();
      if (t && !t.next_sibling() && (t.type() == pugi::node_pcdata || t.type() == pugi::node_cdata)) m.register_whole(t.value(), k);
    }
    for (pugi::xml_attribute a = e.first_attribute(); a; a = a.next_attribute())
      if (is_whole_person_attr(local_name(a.name()), eln)) m.register_whole(a.value(), "PERSON");
  }
}

/// 1 つの XML パートに置換を掛ける。変わったら doc を書き換えて true。
inline bool mask_xml_doc(pugi::xml_document& doc, Masker& m) {
  bool changed = false;

  // --- 属性 ---
  for (auto& e : all_elements(doc)) {
    const std::string eln = local_name(e.name());
    for (pugi::xml_attribute a = e.first_attribute(); a; a = a.next_attribute()) {
      const std::string aln = local_name(a.name());
      const std::string v = a.value();
      if (v.empty()) continue;
      if (is_whole_person_attr(aln, eln)) {
        const std::string nv = m.whole(v, "PERSON");
        if (nv != v) { a.set_value(nv.c_str()); changed = true; }
      } else if (aln == "initials") {
        a.set_value("");
        changed = true;
      } else if (is_apply_attr(aln, eln, v)) {
        const std::string nv = m.apply(v);
        if (nv != v) { a.set_value(nv.c_str()); changed = true; }
      }
    }
  }

  // --- テキスト（段落単位の二段構え）---
  for (auto& g : text_groups(doc)) {
    if (g.refs.size() == 1) {
      TextRef& r = g.refs[0];
      const std::string v = r.pc.value();
      if (const char* k = whole_kind_for_element(local_name(r.elem.name()))) {
        const std::string nv = m.whole(v, k);
        if (nv != v) { r.pc.set_value(nv.c_str()); changed = true; }
        continue;
      }
      const std::string nv = m.apply(v);
      if (nv != v) { r.pc.set_value(nv.c_str()); changed = true; }
      continue;
    }
    // 複数ノード: まず段落全体で「変わるか」だけ見る（大半の段落は何も無い）
    const std::string joined0 = joined_text(g);
    if (m.apply(joined0, false) == joined0) continue;
    for (auto& r : g.refs) {
      const std::string v = r.pc.value();
      const std::string nv = m.apply(v);
      if (nv != v) { r.pc.set_value(nv.c_str()); changed = true; }
    }
    // run をまたいで残ったものがあれば、その段落だけ 1 本にまとめる
    const std::string joined1 = joined_text(g);
    const std::string masked1 = m.apply(joined1);
    if (masked1 != joined1) {
      // 本文側（t）の先頭ノードに全文を入れる。削除履歴（delText）しか無ければそれに。
      std::size_t first = 0;
      for (std::size_t i = 0; i < g.refs.size(); ++i)
        if (local_name(g.refs[i].elem.name()) == "t") { first = i; break; }
      for (std::size_t i = 0; i < g.refs.size(); ++i) {
        if (i == first) {
          g.refs[i].pc.set_value(masked1.c_str());
          // Word の w:t は前後の空白を xml:space="preserve" 無しでは捨てる
          if (has_edge_space(masked1) && prefix_of(g.refs[i].elem.name()) == "w:" &&
              !g.refs[i].elem.attribute("xml:space"))
            g.refs[i].elem.append_attribute("xml:space").set_value("preserve");
        } else {
          g.refs[i].pc.set_value("");
        }
      }
      changed = true;
    }
  }
  return changed;
}

/// 検知に掛けるテキスト: 段落ごとの連結と、置換対象になる属性値。
inline void append_detection_text(const pugi::xml_document& doc, std::string& out) {
  for (const auto& g : text_groups(doc)) {
    const std::string s = joined_text(g);
    if (!utf8::trim(s).empty()) out += s + "\n";
  }
  for (const auto& x : doc.select_nodes("//@*")) {
    const pugi::xml_attribute a = x.attribute();
    const std::string aln = local_name(a.name());
    if (aln == "name" || aln == "descr" || aln == "title" || aln == "display" || aln == "tooltip") {
      const std::string v = a.value();
      if (!utf8::trim(v).empty()) out += v + "\n";
    }
  }
}

inline bool is_xml_part(const std::string& name) {
  const auto n = name.size();
  return (n > 4 && name.compare(n - 4, 4, ".xml") == 0) || (n > 5 && name.compare(n - 5, 5, ".rels") == 0);
}

/// 検知のテキスト集めでは飛ばしてよい定型パート（文字情報が無いか、スタイル名だけ）。
inline bool is_boilerplate(const std::string& name) {
  static const char* exact[] = {"[Content_Types].xml", "word/styles.xml", "word/settings.xml",
                                "word/fontTable.xml", "word/webSettings.xml", "word/numbering.xml",
                                "ppt/presProps.xml", "ppt/viewProps.xml", "ppt/tableStyles.xml",
                                "xl/styles.xml", "xl/calcChain.xml"};
  for (const char* e : exact)
    if (name == e) return true;
  static const char* prefixes[] = {"word/theme/", "ppt/theme/", "ppt/slideLayouts/", "ppt/slideMasters/", "xl/theme/"};
  for (const char* p : prefixes)
    if (name.rfind(p, 0) == 0) return true;
  return name.size() > 5 && name.compare(name.size() - 5, 5, ".rels") == 0;
}

// ------------------------------------------------------------------ 表の列種別（xlsx / csv）
/// 全角英数を半角にし、ASCII を大文字にする（見出し語の照合用。C# の NFKC+ToUpper の簡易版）。
inline std::string fold_header(const std::string& s) {
  std::string out;
  for (std::size_t i = 0; i < s.size();) {
    std::size_t n;
    char32_t cp = utf8::decode_cp(s, i, &n);
    i += n;
    if (cp >= 0xFF01 && cp <= 0xFF5E) cp = cp - 0xFF01 + 0x21;  // 全角 ASCII → 半角
    if (cp == 0x3000 || cp == ' ' || cp == '\t') continue;        // 「氏　名」の空白は無視
    if (cp >= 'a' && cp <= 'z') cp = cp - 'a' + 'A';
    if (cp < 0x80) {
      out += static_cast<char>(cp);
    } else {
      // UTF-8 に戻す（3 バイトまでで足りる範囲）
      if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
      else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
      else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    }
  }
  return out;
}

/// 見出し語から列の種別を推定する。Excel アドイン（ColumnRules.SuggestFromHeader）と同じ語彙。
/// 確度の高い語だけ。曖昧な語（顧客名・名称・担当）は検出密度に任せる。空は「分からない」。
inline std::string suggest_from_header(const std::string& header) {
  const std::string h = utf8::trim(header);
  if (h.empty()) return "";
  const std::string u = fold_header(h);
  auto has = [&](const char* kw) { return u.find(kw) != std::string::npos; };
  if (has("郵便")) return "";  // 郵便番号は番号系の正規表現で拾う
  if (has("メール") || has("MAIL")) return "EMAIL";
  if (has("電話") || has("TEL") || has("携帯") || has("FAX") || has("ファックス") || has("内線")) return "PHONE";
  if (has("住所") || has("所在地") || has("宛先") || has("送付先")) return "LOCATION";
  if (has("会社") || has("法人") || has("取引先") || has("企業") || has("団体") || has("組織名") || has("勤務先"))
    return "ORGANIZATION";
  if (has("氏名") || has("名前") || has("姓名") || has("担当者") || has("申請者") || has("代表者") || has("責任者") ||
      has("作成者") || has("承認者") || has("依頼者") || has("紹介者") || has("フリガナ") || has("ふりがな") ||
      u == "姓" || u == "名" || u == "氏" || u == "セイ" || u == "メイ")
    return "PERSON";
  static const re::Regex id_word{R"((^|[^A-Z])ID($|[^A-Z]))"};
  static const re::Regex no_word{R"((^|[^A-Z])NO\.?($|[^A-Z]))"};
  if (has("番号") || has("コード") || has("ナンバー") || has("№") || !id_word.finditer(u).empty() || !no_word.finditer(u).empty())
    return "ID";
  return "";
}

inline std::string kind_from_category(const std::string& cat) {
  if (cat == "person") return "PERSON";
  if (cat == "company") return "ORGANIZATION";
  if (cat == "address") return "LOCATION";
  if (cat == "email") return "EMAIL";
  if (cat == "phone") return "PHONE";
  return "";  // postal は列にしない
}

/// 見出し行 hi の表に対して、列番号 → 種別 を決める。見出し語で決まらなければ検出密度
/// （データセルの 6 割以上が同じ種別で当たる、2 セル以上）。データ行が 2 行未満の表は
/// 列指定しない（申請書のような方眼紙フォームで「氏名」の下の見出し語を人名として
/// 潰さないため。セルは自由記述として NER と正規表現で伏せられる）。
inline std::map<int, std::string> suggest_column_kinds(const std::vector<std::vector<std::string>>& rows,
                                                       std::size_t hi,
                                                       const std::vector<tokenizer::ConfirmedTerm>& confirmed) {
  std::map<int, std::string> kinds;
  if (hi >= rows.size()) return kinds;
  const auto& headers = rows[hi];
  for (std::size_t c = 0; c < headers.size(); ++c) {
    std::vector<const std::string*> data;
    for (std::size_t r = hi + 1; r < rows.size(); ++r)
      if (c < rows[r].size() && !utf8::trim(rows[r][c]).empty()) data.push_back(&rows[r][c]);
    if (data.size() < 2) continue;
    std::string k = suggest_from_header(headers[c]);
    if (k.empty()) {
      std::map<std::string, std::size_t> count;
      for (const auto* cell : data) {
        std::set<std::string> cats;
        for (const auto& sp : tokenizer::find_mask_spans(*cell, confirmed, nullptr, false)) {
          const std::string kk = kind_from_category(sp.category);
          if (!kk.empty()) cats.insert(kk);
        }
        for (const auto& kk : cats) ++count[kk];
      }
      std::string best;
      std::size_t bestn = 0;
      for (const auto& [kk, n] : count)
        if (n > bestn) { best = kk; bestn = n; }
      if (bestn * 10 >= data.size() * 6) k = best;
    }
    if (!k.empty()) kinds[static_cast<int>(c)] = k;
  }
  return kinds;
}

// ------------------------------------------------------------------ xlsx
/// ワークシート 1 枚のセルを置換する。shared は sharedStrings の表示文字列。
/// 戻り: 変わったか。refs には処理後も sharedStrings を参照するインデックスを足す。
inline bool mask_sheet(pugi::xml_document& doc, const std::vector<std::string>& shared,
                       const std::map<int, std::string>& kinds, std::size_t hi, Masker& m,
                       std::set<int>& refs) {
  bool changed = false;
  int seq = 0;
  for (const auto& rn : doc.select_nodes("//*[local-name()='row']")) {
    pugi::xml_node row = rn.node();
    ++seq;
    int rnum = row.attribute("r").as_int(0);
    if (rnum <= 0) rnum = seq;
    int cseq = -1;
    for (pugi::xml_node c = row.first_child(); c; c = c.next_sibling()) {
      if (c.type() != pugi::node_element || !ooxml::is_cell_node(c.name())) continue;
      ++cseq;
      const std::string ref = c.attribute("r").value();
      int col = ooxml::col_of(ref);
      if (col < 0) col = cseq;
      const std::string type = c.attribute("t").value();
      const std::string pfx = prefix_of(c.name());
      pugi::xml_node v = c.find_child([](pugi::xml_node n) { return local_name(n.name()) == "v"; });
      pugi::xml_node f = c.find_child([](pugi::xml_node n) { return local_name(n.name()) == "f"; });
      pugi::xml_node is = c.find_child([](pugi::xml_node n) { return local_name(n.name()) == "is"; });

      std::string value;
      int sidx = -1;
      if (type == "s") {
        sidx = v ? numparse::to_int(v.text().get(), -1) : -1;
        if (sidx >= 0 && sidx < static_cast<int>(shared.size())) value = shared[static_cast<std::size_t>(sidx)];
      } else if (type == "inlineStr") {
        for (const auto& t : c.select_nodes(".//*[local-name()='t' and not(ancestor::*[local-name()='rPh'])]"))
          value += t.node().text().get();
      } else if (v) {
        value = v.text().get();  // 数値・str・b・e
      }

      const auto kit = kinds.find(col);
      const bool whole = kit != kinds.end() && static_cast<std::size_t>(rnum) > hi + 1 && !utf8::trim(value).empty();
      std::string nv;
      if (whole) {
        nv = m.whole(value, kit->second);
      } else if (type == "s" || type == "inlineStr" || type == "str") {
        nv = m.apply(value);
      } else {
        nv = value;  // 数値・日付・論理値はそのまま
      }
      if (nv == value) {
        if (type == "s" && sidx >= 0) refs.insert(sidx);
        continue;
      }
      changed = true;
      // 書き込み。数式セルは inlineStr にできないので <v> を文字列結果として差し替える。
      if (f) {
        c.remove_attribute("t");
        c.append_attribute("t").set_value("str");
        if (!v) v = c.append_child((pfx + "v").c_str());
        v.text().set(nv.c_str());
        continue;
      }
      if (v) c.remove_child(v);
      if (is) c.remove_child(is);
      pugi::xml_attribute ta = c.attribute("t");
      if (!ta) ta = c.append_attribute("t");
      ta.set_value("inlineStr");
      pugi::xml_node t = c.append_child((pfx + "is").c_str()).append_child((pfx + "t").c_str());
      if (has_edge_space(nv)) t.append_attribute("xml:space").set_value("preserve");
      t.append_child(pugi::node_pcdata).set_value(nv.c_str());
    }
  }
  return changed;
}

/// 参照されなくなった共有文字列を空にする（列指定で inlineStr に変えたセルの元の値が、
/// 画面には出ないのに XML に残るのを防ぐ）。参照の残る si は後段の汎用置換（恒等のはず）に任せる。
inline bool blank_unreferenced_si(pugi::xml_document& sst, const std::set<int>& refs) {
  bool changed = false;
  int idx = -1;
  for (const auto& x : sst.select_nodes("//*[local-name()='si']")) {
    pugi::xml_node si = x.node();
    ++idx;
    if (refs.count(idx)) continue;
    // 既に空なら触らない
    bool empty = true;
    for (const auto& t : si.select_nodes(".//*[local-name()='t']"))
      if (*t.node().text().get()) { empty = false; break; }
    if (empty) continue;
    const std::string pfx = prefix_of(si.name());
    si.remove_children();
    si.append_child((pfx + "t").c_str()).append_child(pugi::node_pcdata).set_value("");
    changed = true;
  }
  return changed;
}

/// si の本文が変わったら、その si のふりがな（rPh / phoneticPr）を落とす。読みだけ残ると名前が割れる。
inline bool drop_phonetic_if_changed(pugi::xml_document& sst, const std::vector<std::string>& before) {
  bool changed = false;
  std::size_t idx = 0;
  for (const auto& x : sst.select_nodes("//*[local-name()='si']")) {
    pugi::xml_node si = x.node();
    std::string now;
    for (const auto& t : si.select_nodes(".//*[local-name()='t' and not(ancestor::*[local-name()='rPh'])]"))
      now += t.node().text().get();
    if (idx < before.size() && now != before[idx]) {
      std::vector<pugi::xml_node> drop;
      for (pugi::xml_node ch = si.first_child(); ch; ch = ch.next_sibling()) {
        const std::string ln = local_name(ch.name());
        if (ln == "rPh" || ln == "phoneticPr") drop.push_back(ch);
      }
      for (auto& d : drop) { si.remove_child(d); changed = true; }
    }
    ++idx;
  }
  return changed;
}

/// 全 XML パートの丸ごと値を確定語に登録する（置換の前に 1 回）。
inline bool register_whole_values_all(const std::vector<ZipEntry>& es, Masker& m, Result& r) {
  for (const auto& e : es) {
    if (e.is_dir || !is_xml_part(e.name)) continue;
    pugi::xml_document d;
    if (!d.load_buffer(e.data.data(), e.data.size(), XML_FLAGS)) { r.error = "XML を解釈できません: " + e.name; return false; }
    register_whole_values(d, m);
  }
  return true;
}

/// xlsx 全体。sheets は (名前, エントリ名)。
inline void mask_xlsx(std::vector<ZipEntry>& es, Masker& m, Result& r) {
  if (!register_whole_values_all(es, m, r)) return;
  const ZipEntry* wb = find_entry(es, "xl/workbook.xml");
  const ZipEntry* rels = find_entry(es, "xl/_rels/workbook.xml.rels");
  const auto sheets = ooxml::sheets_from_xml(wb ? wb->data : "", rels ? rels->data : "");
  ZipEntry* sst = find_entry(es, "xl/sharedStrings.xml");

  pugi::xml_document sst_doc;
  std::vector<std::string> shared;
  if (sst) {
    if (!sst_doc.load_buffer(sst->data.data(), sst->data.size(), XML_FLAGS)) { r.error = "sharedStrings.xml を解釈できません"; return; }
    for (const auto& si : sst_doc.select_nodes("//*[local-name()='si']")) {
      std::string s;
      for (const auto& t : si.node().select_nodes(".//*[local-name()='t' and not(ancestor::*[local-name()='rPh'])]"))
        s += t.node().text().get();
      shared.push_back(s);
    }
  }

  struct Sheet { ZipEntry* e; pugi::xml_document doc; std::vector<std::vector<std::string>> grid; std::size_t hi; std::map<int, std::string> kinds; };
  std::vector<std::unique_ptr<Sheet>> parsed;
  for (const auto& ns : sheets) {
    ZipEntry* e = find_entry(es, ns.second);
    if (!e) continue;
    auto sh = std::make_unique<Sheet>();
    sh->e = e;
    if (!sh->doc.load_buffer(e->data.data(), e->data.size(), XML_FLAGS)) { r.error = "シートを解釈できません: " + ns.second; return; }
    sh->grid = ooxml::sheet_rows(e->data, shared);
    sh->hi = sh->grid.empty() ? 0 : extractors::detect_header_row(sh->grid, {});
    sh->kinds = suggest_column_kinds(sh->grid, sh->hi, m.confirmed);
    parsed.push_back(std::move(sh));
  }
  // 1) 列指定の値を全シート分登録（強い値は他のセルへ波及する）
  for (const auto& sh : parsed)
    for (std::size_t rr = sh->hi + 1; rr < sh->grid.size(); ++rr)
      for (const auto& [col, kind] : sh->kinds)
        if (static_cast<std::size_t>(col) < sh->grid[rr].size()) m.register_whole(sh->grid[rr][static_cast<std::size_t>(col)], kind);
  // 2) セル置換 → 汎用置換（ヘッダー/フッター・ハイパーリンク表示・数式など）
  std::set<int> refs;
  for (auto& sh : parsed) {
    bool ch = mask_sheet(sh->doc, shared, sh->kinds, sh->hi, m, refs);
    ch = mask_xml_doc(sh->doc, m) || ch;
    if (ch) { sh->e->data = serialize(sh->doc); r.changed = true; }
  }
  // 3) 共有文字列: 参照の切れた si を空に、残りは汎用置換（恒等のはず）、変わった si のふりがなを落とす
  if (sst) {
    bool ch = blank_unreferenced_si(sst_doc, refs);
    ch = mask_xml_doc(sst_doc, m) || ch;
    ch = drop_phonetic_if_changed(sst_doc, shared) || ch;
    if (ch) { sst->data = serialize(sst_doc); r.changed = true; }
  }
  // 4) その他のパート（コメント・図形・グラフ・ピボット・文書プロパティ・rels）
  std::set<std::string> done;
  for (const auto& sh : parsed) done.insert(sh->e->name);
  if (sst) done.insert(sst->name);
  for (auto& e : es) {
    if (e.is_dir || done.count(e.name) || !is_xml_part(e.name)) continue;
    pugi::xml_document d;
    if (!d.load_buffer(e.data.data(), e.data.size(), XML_FLAGS)) { r.error = "XML を解釈できません: " + e.name; return; }
    if (mask_xml_doc(d, m)) { e.data = serialize(d); r.changed = true; }
  }
}

// ------------------------------------------------------------------ docx / pptx
inline void mask_generic_ooxml(std::vector<ZipEntry>& es, Masker& m, Result& r) {
  if (!register_whole_values_all(es, m, r)) return;
  for (auto& e : es) {
    if (e.is_dir || !is_xml_part(e.name)) continue;
    pugi::xml_document d;
    if (!d.load_buffer(e.data.data(), e.data.size(), XML_FLAGS)) { r.error = "XML を解釈できません: " + e.name; return; }
    if (mask_xml_doc(d, m)) { e.data = serialize(d); r.changed = true; }
  }
}

// ------------------------------------------------------------------ 安全ゲート（ZIP 全体）
/// 全 XML パートのテキストノードと属性値に対応表の値が残っていないか。
inline std::vector<std::string> gate_entries(const std::vector<ZipEntry>& es, const Masker& m, std::string& err) {
  std::set<std::string> seen;
  std::vector<std::string> leaks;
  static const bool debug = std::getenv("JPPII_GATE_DEBUG") != nullptr;  // 開発用: どのパートで鳴ったか
  std::string where;
  auto add = [&](const std::vector<std::string>& ls) {
    for (const auto& l : ls) {
      if (debug) std::fprintf(stderr, "    gate: %s <- %s\n", l.c_str(), where.c_str());
      if (seen.insert(l).second) leaks.push_back(l);
    }
  };
  for (const auto& e : es) {
    if (e.is_dir || !is_xml_part(e.name)) continue;
    pugi::xml_document d;
    if (!d.load_buffer(e.data.data(), e.data.size(), XML_FLAGS)) { err = "XML を解釈できません: " + e.name; return leaks; }
    for (pugi::xml_node n = d.first_child(); n; ) {
      if (n.type() == pugi::node_pcdata || n.type() == pugi::node_cdata) {
        if (debug) where = e.name + " text(" + n.parent().name() + ")=" + std::string(n.value()).substr(0, 60);
        if (!ws_only(n.value())) add(m.gate(n.value(), true));
      } else if (n.type() == pugi::node_element) {
        for (pugi::xml_attribute a = n.first_attribute(); a; a = a.next_attribute()) {
          if (debug) where = e.name + " attr(" + n.name() + "/@" + a.name() + ")=" + std::string(a.value()).substr(0, 60);
          if (*a.value()) add(m.gate(a.value(), false, true));
        }
      }
      if (n.first_child()) n = n.first_child();
      else {
        while (n && !n.next_sibling()) n = n.parent();
        if (n) n = n.next_sibling();
      }
    }
  }
  return leaks;
}

/// 中身を確認できないパート（画像・埋め込み・マクロ）があれば警告にする。
inline void warn_binary_parts(const std::vector<ZipEntry>& es, Result& r) {
  std::size_t media = 0, embed = 0;
  bool vba = false;
  for (const auto& e : es) {
    if (e.is_dir) continue;
    if (e.name.find("/media/") != std::string::npos) ++media;
    else if (e.name.find("/embeddings/") != std::string::npos) ++embed;
    else if (e.name.find("vbaProject.bin") != std::string::npos) vba = true;
  }
  if (media) r.warnings.push_back("画像 " + std::to_string(media) + " 件は中身を確認できません");
  if (embed) r.warnings.push_back("埋め込みオブジェクト " + std::to_string(embed) + " 件は中身を確認できません");
  if (vba) r.warnings.push_back("マクロ（vbaProject.bin）は中身を確認できません");
}

/// 検知に掛けるテキスト（OOXML）。kind は docx / pptx / xlsx。
inline std::string detection_text(const std::vector<ZipEntry>& es, const std::string& kind) {
  std::string out;
  if (kind == "xlsx") {
    // 表は行ごとに tab 連結（read_xlsx_prose と同じ形）。見出し行の検出に使う grid と同じ関数で読む
    const ZipEntry* wb = find_entry(es, "xl/workbook.xml");
    const ZipEntry* rels = find_entry(es, "xl/_rels/workbook.xml.rels");
    const ZipEntry* sst = find_entry(es, "xl/sharedStrings.xml");
    std::vector<std::string> shared;
    if (sst) {
      pugi::xml_document d;
      if (d.load_buffer(sst->data.data(), sst->data.size(), XML_FLAGS))
        for (const auto& si : d.select_nodes("//*[local-name()='si']")) {
          std::string s;
          for (const auto& t : si.node().select_nodes(".//*[local-name()='t' and not(ancestor::*[local-name()='rPh'])]"))
            s += t.node().text().get();
          shared.push_back(s);
        }
    }
    std::set<std::string> done;
    for (const auto& ns : ooxml::sheets_from_xml(wb ? wb->data : "", rels ? rels->data : "")) {
      const ZipEntry* e = find_entry(es, ns.second);
      if (!e) continue;
      done.insert(e->name);
      out += ooxml::sheet_prose(e->data, shared) + "\n";
      // ヘッダー/フッター・ハイパーリンク表示などシート内の残り
      pugi::xml_document d;
      if (d.load_buffer(e->data.data(), e->data.size(), XML_FLAGS)) {
        for (const auto& x : d.select_nodes("//*[local-name()='headerFooter']//text()")) out += std::string(x.node().value()) + "\n";
        for (const auto& x : d.select_nodes("//*[local-name()='hyperlink']/@*")) {
          const std::string ln = local_name(x.attribute().name());
          if (ln == "display" || ln == "tooltip") out += std::string(x.attribute().value()) + "\n";
        }
      }
    }
    if (sst) done.insert(sst->name);
    for (const auto& e : es) {
      if (e.is_dir || done.count(e.name) || !is_xml_part(e.name) || is_boilerplate(e.name)) continue;
      pugi::xml_document d;
      if (d.load_buffer(e.data.data(), e.data.size(), XML_FLAGS)) append_detection_text(d, out);
    }
    return out;
  }
  for (const auto& e : es) {
    if (e.is_dir || !is_xml_part(e.name) || is_boilerplate(e.name)) continue;
    pugi::xml_document d;
    if (d.load_buffer(e.data.data(), e.data.size(), XML_FLAGS)) append_detection_text(d, out);
  }
  return out;
}

/// OOXML 1 ファイルを置換して ZIP に組み直す。kind は docx / pptx / xlsx（docm/xlsm/pptm も同じ）。
inline Result rewrite_ooxml(const std::vector<ZipEntry>& entries_in, const std::string& kind, Masker& m) {
  Result r;
  std::vector<ZipEntry> es = entries_in;
  warn_binary_parts(es, r);
  if (kind == "xlsx") mask_xlsx(es, m, r);
  else mask_generic_ooxml(es, m, r);
  if (!r.error.empty()) return r;
  std::string err;
  r.leaks = gate_entries(es, m, err);
  if (!err.empty()) { r.error = err; return r; }
  if (r.changed && !zip_build(es, r.bytes, err)) r.error = err;
  return r;
}

// ------------------------------------------------------------------ 平文（txt / csv）
enum class Enc { Utf8Bom, Utf8, Cp932, Unknown };

/// 文字コードを判定して復号する（extractors::decode_text_bytes と同じ順: BOM → UTF-8 → cp932）。
inline Enc decode_text(const std::string& data, std::string& text) {
  if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF &&
      static_cast<unsigned char>(data[1]) == 0xBB && static_cast<unsigned char>(data[2]) == 0xBF) {
    text = utf8::repair(data.substr(3));
    return Enc::Utf8Bom;
  }
  if (utf8::is_valid(data)) { text = data; return Enc::Utf8; }
  if (encoding::cp932_to_utf8(data, text)) return Enc::Cp932;
  text = utf8::repair(data);
  return Enc::Unknown;
}

/// UTF-8 → cp932。表せない文字があれば false（黙って「?」にしない）。
inline bool utf8_to_cp932(const std::string& in, std::string& out) {
#ifdef _WIN32
  const int wn = ::MultiByteToWideChar(CP_UTF8, 0, in.data(), static_cast<int>(in.size()), nullptr, 0);
  if (wn <= 0) return in.empty();
  std::wstring w(static_cast<std::size_t>(wn), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, in.data(), static_cast<int>(in.size()), &w[0], wn);
  BOOL used = FALSE;
  const int n = ::WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, w.data(), wn, nullptr, 0, nullptr, &used);
  if (n <= 0 || used) return false;
  std::string s(static_cast<std::size_t>(n), '\0');
  if (::WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, w.data(), wn, &s[0], n, nullptr, &used) <= 0 || used) return false;
  out.swap(s);
  return true;
#else
  const iconv_t cd = ::iconv_open("CP932", "UTF-8");
  if (cd == reinterpret_cast<iconv_t>(-1)) return false;
  std::string s(in.size() * 2 + 8, '\0');
  char* inbuf = const_cast<char*>(in.data());
  std::size_t inleft = in.size();
  char* outbuf = &s[0];
  std::size_t outleft = s.size();
  bool ok = true;
  while (inleft > 0) {
    const std::size_t rr = ::iconv(cd, &inbuf, &inleft, &outbuf, &outleft);
    if (rr != static_cast<std::size_t>(-1)) break;
    if (errno == E2BIG) {
      const std::size_t used = s.size() - outleft;
      s.resize(s.size() * 2);
      outbuf = &s[0] + used;
      outleft = s.size() - used;
      continue;
    }
    ok = false;
    break;
  }
  ::iconv_close(cd);
  if (!ok) return false;
  s.resize(s.size() - outleft);
  out.swap(s);
  return true;
#endif
}

/// 元の文字コードで書き戻す。cp932 に戻せなければ UTF-8 で書き、warnings に残す。
inline std::string encode_text(const std::string& text, Enc enc, Result& r) {
  switch (enc) {
    case Enc::Utf8Bom: return std::string("\xEF\xBB\xBF") + text;
    case Enc::Utf8: return text;
    case Enc::Cp932: {
      std::string s;
      if (utf8_to_cp932(text, s)) return s;
      r.warnings.push_back("cp932 に戻せない文字があるため UTF-8 で書き戻しました");
      return text;
    }
    case Enc::Unknown:
    default:
      r.warnings.push_back("文字コードを判定できなかったため UTF-8 で書き戻しました（不正なバイトは U+FFFD）");
      return text;
  }
}

/// txt / md: 本文全体を置換。
inline Result rewrite_text(const std::string& data, Masker& m) {
  Result r;
  std::string text;
  const Enc enc = decode_text(data, text);
  const std::string masked = m.apply(text);
  r.leaks = m.gate(masked, true);
  if (masked != text) {
    r.changed = true;
    r.bytes = encode_text(masked, enc, r);
  }
  return r;
}

/// csv の行を RFC 4180 で書き戻す（必要なフィールドだけ引用符で囲む）。
inline std::string csv_serialize(const std::vector<std::vector<std::string>>& rows, const std::string& eol, bool trailing_eol) {
  std::string out;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (i) out += eol;
    for (std::size_t c = 0; c < rows[i].size(); ++c) {
      if (c) out += ',';
      const std::string& f = rows[i][c];
      if (f.find_first_of(",\"\r\n") == std::string::npos) { out += f; continue; }
      out += '"';
      for (char ch : f) { if (ch == '"') out += '"'; out += ch; }
      out += '"';
    }
  }
  if (trailing_eol && !rows.empty()) out += eol;
  return out;
}

/// csv の検知用テキスト（行を tab 連結。xlsx と同じ形）。
inline std::string csv_detection_text(const std::vector<std::vector<std::string>>& rows) {
  std::string out;
  for (const auto& row : rows) {
    std::string line;
    for (const auto& c : row) { if (utf8::trim(c).empty()) continue; if (!line.empty()) line += '\t'; line += c; }
    if (!line.empty()) out += line + "\n";
  }
  return out;
}

/// csv: 見出し行を推定し、列指定の列はセル丸ごと、他は確定語＋正規表現。
inline Result rewrite_csv(const std::string& data, Masker& m) {
  Result r;
  std::string text;
  const Enc enc = decode_text(data, text);
  auto rows = extractors::parse_csv(text);
  const std::string eol = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  const bool trailing = !text.empty() && (text.back() == '\n' || text.back() == '\r');
  const std::size_t hi = rows.empty() ? 0 : extractors::detect_header_row(rows, {});
  const auto kinds = suggest_column_kinds(rows, hi, m.confirmed);
  for (std::size_t rr = hi + 1; rr < rows.size(); ++rr)
    for (const auto& [col, kind] : kinds)
      if (static_cast<std::size_t>(col) < rows[rr].size()) m.register_whole(rows[rr][static_cast<std::size_t>(col)], kind);
  bool changed = false;
  for (std::size_t rr = 0; rr < rows.size(); ++rr) {
    for (std::size_t c = 0; c < rows[rr].size(); ++c) {
      std::string& cell = rows[rr][c];
      if (utf8::trim(cell).empty()) continue;
      const auto kit = kinds.find(static_cast<int>(c));
      const std::string nv = (kit != kinds.end() && rr > hi) ? m.whole(cell, kit->second) : m.apply(cell);
      if (nv != cell) { cell = nv; changed = true; }
    }
  }
  const std::string out = csv_serialize(rows, eol, trailing);
  r.leaks = m.gate(out, true);
  if (changed) {
    r.changed = true;
    r.bytes = encode_text(out, enc, r);
  }
  return r;
}

}  // namespace inplace
