#include "latex_packages.h"

#include <array>
#include <cctype>
#include <cstddef>
#include <set>

namespace grparse::render {

namespace {

const std::set<std::string_view>& amsmath_environments() {
  static const std::set<std::string_view> kNames = {
      "Bmatrix", "Vmatrix", "align", "align*", "alignat", "alignat*",
      "alignedat", "aligned", "bmatrix", "cases", "equation*", "flalign",
      "flalign*", "gather", "gather*", "gathered", "matrix", "multline",
      "multline*", "pmatrix", "smallmatrix", "split", "subarray", "vmatrix"};
  return kNames;
}

const std::set<std::string_view>& amsmath_commands() {
  static const std::set<std::string_view> kNames = {
      "binom", "boldsymbol", "boxed", "cfrac", "dbinom", "ddddot", "dddot",
      "dfrac", "dotsb", "dotsc", "dotsi", "dotsm", "dotso", "eqref", "genfrac",
      "hdotsfor", "idotsint", "iiiint", "iiint", "iint", "impliedby", "implies",
      "injlim", "intertext", "lVert", "lvert", "mod", "nobreakdash",
      "operatorname", "overleftrightarrow", "overset", "pmb", "pod", "projlim",
      "rVert", "rvert", "sideset", "substack", "tag", "tbinom", "text", "tfrac",
      "underleftarrow", "underleftrightarrow", "underrightarrow", "underset",
      "varDelta", "varGamma", "varLambda", "varOmega", "varPhi", "varPi",
      "varPsi", "varSigma", "varTheta", "varUpsilon", "varXi", "varinjlim",
      "varliminf", "varlimsup", "varprojlim", "xleftarrow", "xrightarrow"};
  return kNames;
}

const std::set<std::string_view>& amssymb_commands() {
  static const std::set<std::string_view> kNames = {
      "Bbbk", "Bumpeq", "Cap", "Cup", "Doteq", "Finv", "Game", "Lleftarrow",
      "Lsh", "Rrightarrow", "Rsh", "Subset", "Supset", "Vdash", "Vvdash",
      "approxeq", "backepsilon", "backprime", "backsim", "backsimeq", "barwedge",
      "because", "beth", "between", "bigstar", "blacklozenge", "blacksquare",
      "blacktriangle", "blacktriangledown", "blacktriangleleft",
      "blacktriangleright", "boxdot", "boxminus", "boxplus", "boxtimes", "bumpeq",
      "centerdot", "circeq", "circlearrowleft", "circlearrowright", "circledS",
      "circledast", "circledcirc", "circleddash", "complement", "curlyeqprec",
      "curlyeqsucc", "curlyvee", "curlywedge", "curvearrowleft",
      "curvearrowright", "daleth", "diagdown", "diagup", "digamma",
      "divideontimes", "doteqdot", "dotplus", "doublebarwedge", "doublecap",
      "doublecup", "downdownarrows", "downharpoonleft", "downharpoonright",
      "eqcirc", "eqsim", "eqslantgtr", "eqslantless", "eth", "fallingdotseq",
      "geqq", "geqslant", "ggg", "gggtr", "gimel", "gnapprox", "gneq", "gneqq",
      "gnsim", "gtrapprox", "gtrdot", "gtreqless", "gtreqqless", "gtrless",
      "gtrsim", "gvertneqq", "hslash", "intercal", "leftarrowtail",
      "leftleftarrows", "leftrightarrows", "leftrightharpoons",
      "leftrightsquigarrow", "leftthreetimes", "leqq", "leqslant", "lessapprox",
      "lessdot", "lesseqgtr", "lesseqqgtr", "lessgtr", "lesssim", "lll", "llless",
      "lnapprox", "lneq", "lneqq", "lnsim", "looparrowleft", "looparrowright",
      "lozenge",
      "ltimes", "lvertneqq", "measuredangle", "multimap", "nLeftarrow",
      "nLeftrightarrow", "nRightarrow", "nVDash", "nVdash", "ncong", "nexists",
      "ngeq", "ngeqq", "ngeqslant", "ngtr", "nleftarrow", "nleftrightarrow",
      "nleq", "nleqq", "nleqslant", "nless", "nmid", "nparallel", "nprec",
      "npreceq", "nrightarrow", "nshortmid", "nshortparallel", "nsim",
      "nsubseteq", "nsubseteqq", "nsucc", "nsucceq", "nsupseteq", "nsupseteqq",
      "ntriangleleft", "ntrianglelefteq", "ntriangleright", "ntrianglerighteq",
      "nvDash", "nvdash", "pitchfork", "precapprox", "preccurlyeq", "precnapprox",
      "precneqq", "precnsim", "precsim", "restriction", "rightarrowtail",
      "rightleftarrows", "rightrightarrows", "rightsquigarrow", "rightthreetimes", "risingdotseq",
      "rtimes", "shortmid", "shortparallel", "smallfrown", "smallsetminus",
      "smallsmile", "sphericalangle", "square", "subseteqq", "subsetneq", "subsetneqq",
      "succapprox", "succcurlyeq", "succnapprox", "succneqq", "succnsim",
      "succsim", "supseteqq", "supsetneq", "supsetneqq", "therefore",
      "thickapprox", "thicksim", "triangledown", "trianglelefteq", "triangleq",
      "trianglerighteq", "twoheadleftarrow",
      "twoheadrightarrow", "upharpoonleft", "upharpoonright", "upuparrows",
      "vDash", "varkappa", "varnothing", "varpropto", "varsubsetneq",
      "varsubsetneqq", "varsupsetneq", "varsupsetneqq", "vartriangle",
      "vartriangleleft", "vartriangleright", "veebar"};
  return kNames;
}

// Characters that formulas keep because LaTeX has no command for them, each
// with a sign that looks like it from fonts every installation has.
struct DrawnCharacter {
  std::string_view utf8;
  std::string_view latex;
};

constexpr std::array<DrawnCharacter, 28> kDrawnCharacters = {{
    {"Α", "\\mathrm{A}"}, {"Β", "\\mathrm{B}"}, {"Ε", "\\mathrm{E}"},
    {"Ζ", "\\mathrm{Z}"}, {"Η", "\\mathrm{H}"}, {"Ι", "\\mathrm{I}"},
    {"Κ", "\\mathrm{K}"}, {"Μ", "\\mathrm{M}"}, {"Ν", "\\mathrm{N}"},
    {"Ο", "\\mathrm{O}"}, {"Ρ", "\\mathrm{P}"}, {"Τ", "\\mathrm{T}"},
    {"Χ", "\\mathrm{X}"}, {"∆", "\\Delta"}, {"ħ", "\\hbar"},
    {"ƛ", "{\\mkern0.75mu\\mathchar'26\\mkern-9.75mu\\lambda}"},
    {"≔", "\\mathrel{:=}"}, {"‰", "\\mbox{\\textperthousand}"},
    {"‱", "\\mbox{\\textpertenthousand}"}, {"€", "\\mbox{\\texteuro}"},
    {"¢", "\\mbox{\\textcent}"}, {"©", "\\mbox{\\textcopyright}"},
    {"®", "\\mbox{\\textregistered}"}, {"™", "\\mbox{\\texttrademark}"},
    {"№", "\\mbox{\\textnumero}"},
    {"⊶", "\\mathrel{\\circ\\mkern-4mu-\\mkern-4mu\\bullet}"},
    {"⊷", "\\mathrel{\\bullet\\mkern-4mu-\\mkern-4mu\\circ}"},
    {"⋰", "\\mathinner{\\mkern1mu\\raise1pt\\hbox{.}\\mkern2mu\\raise4pt\\hbox{.}"
          "\\mkern2mu\\raise7pt\\hbox{.}\\mkern1mu}"},
}};

bool letter(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; }

}  // namespace

void LatexPackages::add_command(std::string_view name) {
  if (name == "oiint") {
    surface_integral_ = true;
  } else if (name == "oiiint") {
    volume_integral_ = true;
  } else if (name == "cancel" || name == "bcancel" || name == "xcancel" ||
             name == "cancelto") {
    cancel_ = true;
  } else if (amsmath_commands().contains(name)) {
    amsmath_ = true;
  } else if (amssymb_commands().contains(name)) {
    amssymb_ = true;
  }
}

void LatexPackages::add_formula(std::string_view latex) {
  for (std::size_t i = 0; i < kDrawnCharacters.size(); ++i) {
    if (latex.contains(kDrawnCharacters[i].utf8)) drawn_.insert(i);
  }
  for (std::size_t at = latex.find('\\'); at < latex.size(); at = latex.find('\\', at)) {
    std::size_t end = ++at;
    while (end < latex.size() && letter(latex[end])) ++end;
    if (end == at) {
      // An escaped character, which may be a backslash itself.
      ++at;
      continue;
    }
    const std::string_view name = latex.substr(at, end - at);
    if (name == "begin" && latex.substr(end).starts_with('{')) {
      const std::size_t close = latex.find('}', end);
      if (close != std::string_view::npos &&
          amsmath_environments().contains(latex.substr(end + 1, close - end - 1))) {
        amsmath_ = true;
      }
    } else {
      add_command(name);
    }
    at = end;
  }
}

std::string LatexPackages::preamble() const {
  std::string out;
  if (amsmath_ || volume_integral_) {
    out += "\\usepackage{amsmath}        % math environments and text\n";
  }
  if (amssymb_) out += "\\usepackage{amssymb}        % math symbols\n";
  if (surface_integral_) out += "\\usepackage{esint}          % surface integrals\n";
  if (cancel_) out += "\\usepackage{cancel}         % struck out math\n";
  if (volume_integral_) {
    // No package sets this one without changing the fonts of the document.
    out += "\\providecommand{\\oiiint}{\\mathop{\\bigcirc\\mkern-27mu\\iiint}\\nolimits}\n";
  }
  if (!drawn_.empty()) {
    out += "\\usepackage{newunicodechar} % characters without a command\n";
  }
  for (const std::size_t i : drawn_) {
    out += "\\newunicodechar{" + std::string(kDrawnCharacters[i].utf8) +
           "}{\\ensuremath{" + std::string(kDrawnCharacters[i].latex) + "}}\n";
  }
  return out;
}

}  // namespace grparse::render
