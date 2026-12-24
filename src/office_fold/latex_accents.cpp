#include "grparse/office_fold/latex_accents.h"

#include <array>
#include <cctype>
#include <map>
#include <utility>

#include "grparse/office_fold/latex_symbols.h"

namespace grparse::office_fold {

namespace {

// A combining mark, its command in math, and the characters Unicode has for
// it on another one: each base with the composed character after it.
struct Accent {
  char32_t mark;
  std::string_view command;
  std::u32string_view pairs;
};

constexpr auto kAccents = std::to_array<Accent>({
      {0x300, "\\grave", U"AÀEÈIÌOÒUÙaàeèiìoòuùÜǛüǜNǸnǹĒḔēḕŌṐōṑWẀwẁÂẦâầĂẰăằÊỀêềÔỒôồƠỜơờƯỪưừ"
       U"YỲyỳЕЀИЍеѐиѝ"},
      {0x301, "\\acute", U"AÁEÉIÍOÓUÚYÝaáeéiíoóuúyýCĆcćLĹlĺNŃnńRŔrŕSŚsśZŹzźÜǗüǘGǴgǵÅǺåǻÆǼæǽ"
       U"ØǾøǿÇḈçḉĒḖēḗÏḮïḯKḰkḱMḾmḿÕṌõṍŌṒōṓPṔpṕŨṸũṹWẂwẃÂẤâấĂẮăắÊẾêếÔỐôốƠỚơớ"
       U"ƯỨưứГЃКЌгѓкќ"},
      {0x302, "\\hat", U"=≙AÂEÊIÎOÔUÛaâeêiîoôuûCĈcĉGĜgĝHĤhĥJĴjĵSŜsŝWŴwŵYŶyŷZẐzẑẠẬạậẸỆẹệỌỘọộ"},
      {0x303, "\\tilde", U"AÃNÑOÕaãnñoõIĨiĩUŨuũVṼvṽÂẪâẫĂẴăẵEẼeẽÊỄêễÔỖôỗƠỠơỡƯỮưữYỸyỹ"},
      {0x304, "\\bar", U"AĀaāEĒeēIĪiīOŌoōUŪuūÜǕüǖÄǞäǟȦǠȧǡÆǢæǣǪǬǫǭÖȪöȫÕȬõȭȮȰȯȱYȲyȳGḠgḡḶḸḷḹ"
       U"ṚṜṛṝИӢиӣУӮуӯ"},
      {0x305, "\\overline", U""},
      {0x306, "\\breve", U"AĂaăEĔeĕGĞgğIĬiĭOŎoŏUŬuŭȨḜȩḝẠẶạặУЎИЙийуўЖӁжӂАӐаӑЕӖеӗ"},
      {0x307, "\\dot", U"=≐-∸CĊcċEĖeėGĠgġIİZŻzżAȦaȧOȮoȯBḂbḃDḊdḋFḞfḟHḢhḣMṀmṁNṄnṅPṖpṗRṘrṙSṠsṡŚṤ"
       U"śṥŠṦšṧṢṨṣṩTṪtṫWẆwẇXẊxẋYẎyẏſẛ"},
      {0x308, "\\ddot", U"AÄEËIÏOÖUÜaäeëiïoöuüyÿYŸHḦhḧÕṎõṏŪṺūṻWẄwẅXẌxẍtẗЕЁІЇеёіїАӒаӓӘӚәӛЖӜ"
       U"жӝЗӞзӟИӤиӥОӦоӧӨӪөӫЭӬэӭУӰуӱЧӴчӵЫӸыӹ"},
      {0x30A, "\\mathring", U"AÅaåUŮuůwẘyẙ"},
      {0x30C, "\\check", U"CČcčDĎdďEĚeěLĽlľNŇnňRŘrřSŠsšTŤtťZŽzžAǍaǎIǏiǐOǑoǒUǓuǔÜǙüǚGǦgǧKǨkǩ"
       U"ƷǮʒǯjǰHȞhȟ"},
      {0x331, "\\underline", U"BḆbḇDḎdḏKḴkḵLḺlḻNṈnṉRṞrṟTṮtṯZẔzẕhẖ"},
      {0x332, "\\underline", U""},
      {0x20D6, "\\overleftarrow", U""},
      {0x20D7, "\\vec", U""},
      {0x20D0, "\\overset{\\leftharpoonup}", U""},
      {0x20D1, "\\overset{\\rightharpoonup}", U""},
      {0x20E1, "\\overleftrightarrow", U""},
      {0x20DB, "\\dddot", U""},
      {0x20DC, "\\ddddot", U""},
      {0x309, "", U"AẢaảÂẨâẩĂẲăẳEẺeẻÊỂêểIỈiỉOỎoỏÔỔôổƠỞơởUỦuủƯỬưửYỶyỷ"},
      {0x30B, "", U"OŐoőUŰuűУӲуӳ"},
      {0x30F, "", U"AȀaȁEȄeȅIȈiȉOȌoȍRȐrȑUȔuȕѴѶѵѷ"},
      {0x311, "", U"AȂaȃEȆeȇIȊiȋOȎoȏRȒrȓUȖuȗ"},
      {0x31B, "", U"OƠoơUƯuư"},
      {0x323, "", U"BḄbḅDḌdḍHḤhḥKḲkḳLḶlḷMṂmṃNṆnṇRṚrṛSṢsṣTṬtṭVṾvṿWẈwẉZẒzẓAẠaạEẸeẹIỊiị"
       U"OỌoọƠỢơợUỤuụƯỰưựYỴyỵ"},
      {0x324, "", U"UṲuṳ"},
      {0x325, "", U"AḀaḁ"},
      {0x326, "", U"SȘsșTȚtț"},
      {0x327, "", U"CÇcçGĢgģKĶkķLĻlļNŅnņRŖrŗSŞsşTŢtţEȨeȩDḐdḑHḨhḩ"},
      {0x328, "", U"AĄaąEĘeęIĮiįUŲuųOǪoǫ"},
      {0x32D, "", U"DḒdḓEḘeḙLḼlḽNṊnṋTṰtṱUṶuṷ"},
      {0x32E, "", U"HḪhḫ"},
      {0x330, "", U"EḚeḛIḬiḭUṴuṵ"},
      {0x337, "\\cancel", U""},
      {0x338, "\\cancel", U"←↚→↛↔↮⇐⇍⇔⇎⇒⇏∃∄∈∉∋∌∣∤∥∦∼≁≃≄≅≇≈≉=≠≡≢≍≭<≮>≯≤≰≥≱≲≴≳≵≶≸≷≹≺⊀≻⊁⊂⊄⊃⊅⊆⊈⊇⊉"
       U"⊢⊬⊨⊭⊩⊮⊫⊯≼⋠≽⋡⊑⋢⊒⋣⊲⋪⊳⋫⊴⋬⊵⋭"},
});

struct Composed {
  char32_t base;
  char32_t mark;
  std::string_view command;
};

const std::map<char32_t, Composed>& composed_characters() {
  static const auto table = [] {
    std::map<char32_t, Composed> out;
    for (const Accent& accent : kAccents) {
      for (size_t i = 0; i + 1 < accent.pairs.size(); i += 2) {
        out.emplace(accent.pairs[i + 1], Composed{accent.pairs[i], accent.mark, accent.command});
      }
    }
    return out;
  }();
  return table;
}

bool ascii_letter(char32_t c) {
  return (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z');
}

// Whether a letter with an accent is a variable rather than a letter of a word.
// No keyboard has a dot or a bar to type after a letter for a word, while
// formulas do; and of the letters from U+1E00 on, which text fonts lack,
// Vietnamese and Welsh have a few.
bool variable(char32_t base, char32_t letter, char32_t mark, bool typed_after) {
  if (!ascii_letter(base) || accent_command(mark).empty()) return false;
  if (typed_after && (mark == 0x304 || mark == 0x307)) return true;
  if (letter == U'ŷ' || letter == U'Ŷ') return true;
  return letter >= 0x1E00 && letter < 0x1F00 &&
         !std::u32string_view(U"ẼẽỲỳỸỹẀẁẂẃẄẅ").contains(letter);
}

}  // namespace

bool combining_mark(char32_t c) {
  return (c >= 0x300 && c < 0x370) || (c >= 0x20D0 && c < 0x2100);
}

std::string_view accent_command(char32_t mark) {
  for (const Accent& accent : kAccents) {
    if (accent.mark == mark) return accent.command;
  }
  return {};
}

char32_t composed(char32_t base, char32_t mark) {
  static const auto table = [] {
    std::map<std::pair<char32_t, char32_t>, char32_t> out;
    for (const Accent& accent : kAccents) {
      for (size_t i = 0; i + 1 < accent.pairs.size(); i += 2) {
        out.emplace(std::pair(accent.pairs[i], accent.mark), accent.pairs[i + 1]);
      }
    }
    return out;
  }();
  const auto found = table.find({base, mark});
  return found == table.end() ? 0 : found->second;
}

std::string words_and_variables(std::string_view command) {
  std::string out;
  out.reserve(command.size());
  char32_t last = 0;
  size_t last_begin = 0;
  // Whether the last character is one of the name of a symbol, as in %beta.
  bool symbol = false;
  bool quoted = false;
  for (size_t at = 0; at < command.size();) {
    if (!quoted && command.substr(at).starts_with("%%")) {
      // A comment has no quotes and no symbols.
      const size_t end = std::min(command.find('\n', at), command.size());
      out += command.substr(at, end - at);
      at = end;
      last = 0;
      continue;
    }
    if (!quoted && command[at] == '\\' && at + 1 < command.size() &&
        std::ispunct(static_cast<unsigned char>(command[at + 1])) != 0) {
      // A sign after a backslash is only itself: it starts no text, no comment
      // and no name of a symbol.
      out += command.substr(at, 2);
      last = static_cast<char32_t>(command[at + 1]);
      last_begin = out.size() - 1;
      symbol = false;
      at += 2;
      continue;
    }
    const char32_t c = next_code_point(command, &at);
    const char32_t both = !symbol && combining_mark(c) ? composed(last, c) : 0;
    if (both != 0 && !variable(last, both, c, true)) {
      out.resize(last_begin);
      last = both;
      append_utf8(both, &out);
      continue;
    }
    if (c == U'"' && !(quoted && last == U'\\')) quoted = !quoted;
    symbol = (c == U'%' && !quoted) || (symbol && (ascii_letter(c) || (c >= U'0' && c <= U'9')));
    last = c;
    last_begin = out.size();
    const auto parts = composed_characters().find(c);
    if (parts != composed_characters().end() &&
        variable(parts->second.base, c, parts->second.mark, false)) {
      append_utf8(parts->second.base, &out);
      last = parts->second.mark;
      last_begin = out.size();
      append_utf8(last, &out);
      continue;
    }
    append_utf8(c, &out);
  }
  return out;
}

std::string accented_latex(char32_t letter) {
  const auto found = composed_characters().find(letter);
  if (found == composed_characters().end() || found->second.command.empty()) return {};
  const char32_t base = found->second.base;
  std::string inside;
  if (base == U'i') {
    // Under an accent the letter has no dot.
    inside = "\\imath";
  } else if (base == U'j') {
    inside = "\\jmath";
  } else if (ascii_letter(base)) {
    inside = static_cast<char>(base);
  } else {
    inside = accented_latex(base);
  }
  if (inside.empty()) return {};
  return std::string(found->second.command) + "{" + inside + "}";
}

}  // namespace grparse::office_fold
