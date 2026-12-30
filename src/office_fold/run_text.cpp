#include "grparse/office_fold/run_text.h"

#include <algorithm>
#include <vector>

#include "grparse/office_fold/value_convert.h"

namespace grparse::office_fold {

namespace {

// Every character attribute of a run. Adjacent runs agreeing on all of them
// are one inline span; a portion boundary the reader cannot see is not a
// formatting boundary.
struct RunKey {
  std::string font;
  float size_pt = 0;
  bool bold = false;
  bool italic = false;
  bool underline = false;
  bool strikethrough = false;
  bool monospace = false;
  bool small_caps = false;
  bool overline = false;
  std::string char_style;
  int32_t highlight_rgb = -1;
  uint32_t color_rgb = 0;
  int escapement = 0;
  std::string language;
  std::string hyperlink;
  // A link's target frame and name are part of the link: two links to one
  // address that open in different frames, or carry different names, are
  // two links and stay two spans.
  std::string hyperlink_target;
  std::string hyperlink_name;
  std::string field_code;
  std::string field_target;

  bool operator==(const RunKey& other) const = default;
};

RunKey run_key(const officev1::TextRun& run) {
  RunKey key;
  key.font = run.font();
  key.size_pt = run.size_pt();
  key.bold = run.weight() >= 150.0f;
  key.italic = run.italic();
  key.underline = run.underline();
  key.strikethrough = run.strikethrough();
  key.monospace = run.monospace();
  key.small_caps = run.small_caps();
  key.overline = run.overline();
  key.char_style = run.char_style();
  key.highlight_rgb = run.highlight_rgb();
  key.color_rgb = run.color_rgb();
  key.escapement = run.escapement();
  key.language = run.language();
  key.hyperlink = run.hyperlink_url();
  key.hyperlink_target = run.hyperlink_target();
  key.hyperlink_name = run.hyperlink_name();
  key.field_code = run.field_code();
  key.field_target = run.field_target();
  return key;
}

// The attributes of one coalesced run, once it is known to be worth a span.
void describe_span(const RunKey& key, const std::string& highlight,
                   const std::string& color, bool formatted,
                   bool language_differs, docv1::InlineSpan* span) {
  if (formatted) {
    docv1::Formatting* formatting = span->mutable_formatting();
    formatting->set_bold(key.bold);
    formatting->set_italic(key.italic);
    formatting->set_underline(key.underline);
    formatting->set_strikethrough(key.strikethrough);
    formatting->set_monospace(key.monospace);
    formatting->set_small_caps(key.small_caps);
    formatting->set_overline(key.overline);
    formatting->set_script(script_for(key.escapement));
  }
  if (!key.char_style.empty()) span->set_style_name(key.char_style);
  if (!highlight.empty()) span->set_highlight_color(highlight);
  if (!key.font.empty()) span->set_font_family(key.font);
  if (key.size_pt > 0) span->set_font_size_pt(key.size_pt);
  if (!color.empty()) span->set_color(color);
  if (language_differs) span->set_language(key.language);
  if (!key.hyperlink.empty()) {
    span->set_hyperlink(key.hyperlink);
    if (!key.hyperlink_target.empty()) {
      span->set_hyperlink_target_frame(key.hyperlink_target);
    }
    if (!key.hyperlink_name.empty()) {
      span->set_hyperlink_name(key.hyperlink_name);
    }
  }
  if (!key.field_code.empty()) span->set_field_code(key.field_code);
}

}  // namespace

bool blank_text(const std::string& text) {
  size_t at = 0;
  while (at < text.size()) {
    const auto lead = static_cast<unsigned char>(text[at]);
    char32_t cp = 0;
    size_t length = 1;
    if (lead < 0x80) {
      cp = lead;
    } else if ((lead >> 5) == 0x6 && at + 1 < text.size()) {
      cp = ((lead & 0x1Fu) << 6) | (static_cast<unsigned char>(text[at + 1]) & 0x3Fu);
      length = 2;
    } else if ((lead >> 4) == 0xE && at + 2 < text.size()) {
      cp = ((lead & 0x0Fu) << 12)
           | ((static_cast<unsigned char>(text[at + 1]) & 0x3Fu) << 6)
           | (static_cast<unsigned char>(text[at + 2]) & 0x3Fu);
      length = 3;
    } else {
      return false;  // a four-byte or malformed sequence is never space
    }
    const bool space =
        (cp >= 0x09 && cp <= 0x0D) || (cp >= 0x1C && cp <= 0x20) || cp == 0x85
        || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200B)
        || cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F
        || cp == 0x3000 || cp == 0xFEFF;
    if (!space) return false;
    at += length;
  }
  return true;
}

std::string concat_runs(const TextRuns& runs) {
  std::string text;
  for (const officev1::TextRun& run : runs) text += run.text();
  return text;
}

long long runs_length(const TextRuns& runs) {
  long long total = 0;
  for (const officev1::TextRun& run : runs) total += run.char_length();
  return total;
}

std::optional<bool> starting_checkbox(const TextRuns& runs) {
  std::optional<bool> state;
  bool over = false;
  for (const officev1::TextRun& run : runs) {
    if (run.text().empty()) continue;
    if (!run.has_checked()) {
      if (!state) return std::nullopt;
      over = true;
    } else if (over || (state && *state != run.checked())) {
      return std::nullopt;
    } else {
      state = run.checked();
    }
  }
  return state;
}

long long add_number(officev1::Paragraph* heading) {
  // It looks like the text after it, not like a link, and is in no link or field.
  const auto plain = std::ranges::find_if(heading->runs(), [](const officev1::TextRun& run) {
    return run.hyperlink_url().empty() && !run.text().empty();
  });
  officev1::TextRun number = plain == heading->runs().end() ? heading->runs(0) : *plain;
  number.clear_hyperlink_url();
  number.clear_hyperlink_target();
  number.clear_hyperlink_name();
  number.clear_field_code();
  number.clear_field_target();
  number.clear_escapement();
  number.clear_checked();
  number.set_char_offset(-1);
  number.set_text(heading->list_label() + " ");
  long long length = 0;
  for (const char byte : number.text()) length += (static_cast<unsigned char>(byte) & 0xC0) != 0x80;
  number.set_char_length(length);
  google::protobuf::RepeatedPtrField<officev1::TextRun> runs;
  *runs.Add() = std::move(number);
  runs.MergeFrom(heading->runs());
  heading->mutable_runs()->Swap(&runs);
  return length;
}

google::protobuf::RepeatedPtrField<officev1::TextRun> cell_runs(const officev1::TableCellData& cell) {
  google::protobuf::RepeatedPtrField<officev1::TextRun> runs;
  std::string text;
  for (int i = 0; i < cell.paragraphs_size(); ++i) {
    if (i > 0) {
      officev1::TextRun* line_break = runs.Add();
      line_break->set_text("\n");
      line_break->set_char_length(1);
      line_break->set_highlight_rgb(-1);
      text += "\n";
    }
    for (const officev1::TextRun& run : cell.paragraphs(i).runs()) {
      *runs.Add() = run;
      text += run.text();
    }
  }
  if (text != cell.text()) runs.Clear();
  return runs;
}

namespace {

// The runs that have text: all but the ones that mark where an object stands.
std::vector<const officev1::TextRun*> text_runs(const TextRuns& all) {
  std::vector<const officev1::TextRun*> runs;
  for (const officev1::TextRun& run : all) {
    if (!marks_object(run)) runs.push_back(&run);
  }
  return runs;
}

}  // namespace

void set_uniform_formatting(const TextRuns& all, docv1::TextItemBase* base) {
  const std::vector<const officev1::TextRun*> runs = text_runs(all);
  if (runs.empty()) return;
  const officev1::TextRun& first = *runs[0];
  bool bold = first.weight() >= 150.0f;
  docv1::Script script = script_for(first.escapement());
  for (const officev1::TextRun* run : runs) {
    if ((run->weight() >= 150.0f) != bold || run->italic() != first.italic()
        || run->underline() != first.underline()
        || run->strikethrough() != first.strikethrough()
        || run->monospace() != first.monospace()
        || run->small_caps() != first.small_caps()
        || run->overline() != first.overline()
        || script_for(run->escapement()) != script) {
      return;
    }
  }
  if (!bold && !first.italic() && !first.underline()
      && !first.strikethrough() && !first.monospace()
      && !first.small_caps() && !first.overline()
      && script == docv1::SCRIPT_UNSPECIFIED) {
    return;
  }
  docv1::Formatting* formatting = base->mutable_formatting();
  formatting->set_bold(bold);
  formatting->set_italic(first.italic());
  formatting->set_underline(first.underline());
  formatting->set_strikethrough(first.strikethrough());
  formatting->set_monospace(first.monospace());
  formatting->set_small_caps(first.small_caps());
  formatting->set_overline(first.overline());
  formatting->set_script(script);
}

void apply_run_hyperlinks(const TextRuns& runs, docv1::TextItemBase* base) {
  for (const officev1::TextRun& run : runs) {
    if (run.hyperlink_url().empty()) continue;
    base->set_hyperlink(run.hyperlink_url());
    return;
  }
}

void add_run_spans(const TextRuns& all, InlineSpans* spans,
                   const std::string& language, const std::string& owner_ref,
                   long long base_offset, AnchorIndex* anchors) {
  const std::vector<const officev1::TextRun*> runs = text_runs(all);
  long long local = base_offset;
  for (size_t index = 0; index < runs.size();) {
    const RunKey key = run_key(*runs[index]);
    long long start = local;
    size_t end_index = index;
    // Adjacent runs agreeing on every attribute are one span: the office
    // core splits portions for reasons a reader never sees.
    while (end_index < runs.size() && run_key(*runs[end_index]) == key) {
      local += runs[end_index]->char_length();
      end_index++;
    }
    index = end_index;
    if (local <= start) continue;
    const std::string color = hex_color(key.color_rgb);
    const bool language_differs =
        !key.language.empty() && key.language != language;
    const bool formatted = key.bold || key.italic || key.underline
        || key.strikethrough || key.monospace || key.small_caps || key.overline
        || script_for(key.escapement) != docv1::SCRIPT_UNSPECIFIED;
    // -1 is the office core's transparent value: a run with no highlight.
    const std::string highlight = key.highlight_rgb >= 0
        ? hex_color_always(static_cast<uint32_t>(key.highlight_rgb))
        : std::string();
    if (!formatted && key.font.empty() && key.size_pt <= 0 && color.empty()
        && !language_differs && key.hyperlink.empty()
        && key.field_code.empty() && key.char_style.empty()
        && highlight.empty()) {
      // Nothing the item does not already say; a span here would be noise.
      continue;
    }
    docv1::InlineSpan* span = spans->Add();
    span->mutable_range()->set_start(clamp32(start));
    span->mutable_range()->set_end(clamp32(local));
    describe_span(key, highlight, color, formatted, language_differs, span);
    if (!key.field_target.empty() && !owner_ref.empty() && anchors != nullptr) {
      // The anchor the reference names may not have streamed yet, so the
      // target is filled in once the whole document has.
      anchors->add_reference(owner_ref, spans->size() - 1, key.field_target);
    }
  }
}

}  // namespace grparse::office_fold
