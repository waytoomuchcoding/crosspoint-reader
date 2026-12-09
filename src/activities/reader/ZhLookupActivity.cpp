#include "ZhLookupActivity.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "SdCardFontSystem.h"
#include "activities/ActivityResult.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {

constexpr size_t ENTRY_BUF_BYTES = 3072;
constexpr size_t CONTEXT_CHARS = zh::MAX_WORD_CHARS - 1;
constexpr int POPUP_MARGIN = 8;
constexpr int POPUP_PAD = 8;
constexpr int POPUP_BORDER = 4;
// DESIGN 4.2: hold 450 ms; repeat after 280 ms, every 90 ms, every 45 ms after 1.2 s.
constexpr unsigned long HOLD_MS = 450;
constexpr unsigned long REPEAT_FIRST_MS = 280;
constexpr unsigned long REPEAT_MS = 90;
constexpr unsigned long REPEAT_FAST_AFTER_MS = 1200;
constexpr unsigned long REPEAT_FAST_MS = 45;
// After a held-button sweep only; single presses draw the preview in-frame.
constexpr unsigned long PREVIEW_DWELL_MS = 600;
// Large headword font shipped with the dictionary (a 48 px Ming bitmap face).
constexpr char HEADWORD_FONT_PATH[] = "/zh/headword.cpfont";
constexpr int HEADWORD_FONT_ID = 0x5A48574F;  // "ZHWO"; outside the FNV-hashed SD ids in practice

}  // namespace

// ---------------------------------------------------------------------------
// Lifecycle

void ZhLookupActivity::onEnter() {
  Activity::onEnter();
  if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseSdFontCaches();
  fontId = bookFontId != 0 ? bookFontId : SETTINGS.getReaderFontId();
  lineHeight = renderer.getLineHeight(fontId);
  // Readings and definitions use the reader family at about half size
  // (pixel fonts ship a 1x file next to the 2x reading size).
  smallFont = renderer.isSdCardFont(fontId) ? sdFontSystem.sizeVariant(fontId, 0.5f) : 0;
  if (smallFont == 0) smallFont = fontId;
  smallLineHeight = renderer.getLineHeight(smallFont);
  loadHeadwordFont();
  titleHeight = headFont ? std::max(lineHeight, renderer.getLineHeight(headFont)) : lineHeight;
  popupHeight = renderer.getScreenHeight() / 2;
  const int content = popupHeight - 2 * (POPUP_PAD + POPUP_BORDER);
  smallLinesPerPage = std::max(2, (content - titleHeight - POPUP_PAD / 2) / std::max(1, smallLineHeight));
  entryBuf = makeUniqueNoThrow<uint8_t[]>(ENTRY_BUF_BYTES);
  if (!entryBuf || !zh::openSharedDict() || !buildPage(pageIndex)) {
    LOG_ERR("ZH", "lookup unavailable");
    cancel();
    return;
  }
  // Tabs fit two pinyin syllables per line ("chuāng zhuàng" wraps once).
  tabWidth = renderer.getTextAdvanceX(smallFont, "zhuàng ", EpdFontFamily::REGULAR, 0) * 3 / 2 + 2 * POPUP_PAD;
  cursor = static_cast<int>(firstOn < chars.size() ? firstOn : 0);
  if (!charMode) {
    cursor = 0;
    bool picked = false;
    for (size_t w = 0; w < words.size(); ++w) {
      if (words[w].first >= firstOn && words[w].first < endOn) {
        cursor = static_cast<int>(w);
        picked = true;
        break;
      }
    }
    if (!picked) {
      for (size_t w = 0; w < words.size(); ++w) {
        if (wordVisible(words[w])) {
          cursor = static_cast<int>(w);
          break;
        }
      }
    }
  }
  if (startInJump) startJump();
  // A button still held from opening this screen (the long-press) must not act here.
  {
    using B = MappedInputManager::Button;
    const unsigned long now = millis();
    const auto held = [&](Key& key, const bool level) {
      key.down = level;
      key.longFired = level;
      key.since = key.lastRepeat = now;
    };
    const bool inJump = focus == Focus::Jump;
    const B jumpB3 = mappedInput.isNavDirectionSwapped() ? B::Right : B::Left;
    const B jumpB4 = mappedInput.isNavDirectionSwapped() ? B::Left : B::Right;
    const B jumpUp = mappedInput.areSidePageButtonsSwapped() ? B::Down : B::Up;
    const B jumpDn = mappedInput.areSidePageButtonsSwapped() ? B::Up : B::Down;
    held(keyConfirm, mappedInput.isPressed(B::Confirm));
    held(keyBack, mappedInput.isPressed(B::Back));
    held(keyLeft, mappedInput.isPressed(inJump ? jumpB3 : B::ScreenLeft));
    held(keyRight, mappedInput.isPressed(inJump ? jumpB4 : B::ScreenRight));
    held(keyUp, mappedInput.isPressed(inJump ? jumpUp : B::ScreenUp));
    held(keyDown, mappedInput.isPressed(inJump ? jumpDn : B::ScreenDown));
  }
  lastMove = millis();
  if (focus == Focus::Cursor) showPreviewNow();
  ready = true;
  requestUpdate();
}

void ZhLookupActivity::onExit() {
  if (zh::sharedDict().isOpen()) {
    zh::sharedDict().close();
  }
  unloadHeadwordFont();
  if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseSdFontCaches();
  if (onPageChanged) onPageChanged(pageIndex);
  Activity::onExit();
}

void ZhLookupActivity::loadHeadwordFont() {
  if (HalMemory::getDefaultHeap().freeBytes < 40 * 1024 || !Storage.exists(HEADWORD_FONT_PATH)) return;
  auto font = makeUniqueNoThrow<SdCardFont>();
  if (!font || !font->load(HEADWORD_FONT_PATH)) {
    LOG_ERR("ZH", "headword font unavailable");
    return;
  }
  if (renderer.getFontMap().count(HEADWORD_FONT_ID)) renderer.removeFont(HEADWORD_FONT_ID);
  renderer.registerSdCardFont(HEADWORD_FONT_ID, font.get());
  // The size argument only feeds CSS-style size matching, unused for this id.
  renderer.insertFont(HEADWORD_FONT_ID, EpdFontFamily(0, font->getEpdFont(0), font->getEpdFont(1), font->getEpdFont(2),
                                                      font->getEpdFont(3)));
  headwordFile = std::move(font);
  headFont = HEADWORD_FONT_ID;
}

void ZhLookupActivity::unloadHeadwordFont() {
  if (!headFont) return;
  renderer.removeFont(headFont);
  headwordFile.reset();
  headFont = 0;
}

// Characters missing from the headword font were bridged into empty glyphs by
// the converter; draw those in the reader font instead.
int ZhLookupActivity::titleCharFont(const int font, const char* ch) const {
  if (font == headFont && renderer.getTextAdvanceX(font, ch, EpdFontFamily::REGULAR, 0) <= 0) return fontId;
  return font;
}

int ZhLookupActivity::titleFontFor(const Reading& rd, const int avail, bool& tradOnPinyin) const {
  tradOnPinyin = false;
  const int wordLen = matchCount > 0 ? matches[matchIndex].len : 1;
  const int hskW = rd.hsk ? POPUP_PAD + renderer.getTextAdvanceX(smallFont, "HSK6", EpdFontFamily::REGULAR, 0) : 0;
  for (const int font : {headFont, fontId, smallFont}) {
    if (!font) continue;
    const int em = renderer.getTextAdvanceX(font, zh::EM_PROBE, EpdFontFamily::REGULAR, 0);
    int baseWidth = hskW;
    for (int k = 0; k < wordLen && selStart + k < cps.size(); ++k) {
      char ch[5] = {};
      utf8AppendCodepoint(ch, cps[selStart + k]);
      baseWidth += renderer.getTextAdvanceX(titleCharFont(font, ch), ch, EpdFontFamily::REGULAR, 0);
      if (k < rd.syllables && rd.zhuyin[k]) baseWidth += zh::rubyWidth(em);
    }
    int tradWidth = 0;
    if (!rd.trad.empty()) {
      const std::string trad = "【" + rd.trad + "】";
      tradWidth = renderer.getTextAdvanceX(font, trad.c_str(), EpdFontFamily::REGULAR, 0);
    }
    if (baseWidth + tradWidth <= avail) return font;
    if (!rd.trad.empty() && baseWidth <= avail) {
      tradOnPinyin = true;
      return font;
    }
  }
  tradOnPinyin = !rd.trad.empty();
  return smallFont;
}

void ZhLookupActivity::cancel() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}

// ---------------------------------------------------------------------------
// Page and text model

bool ZhLookupActivity::extractChars(const Page& src, const bool visible, std::vector<CharBox>& out,
                                    bool& breakAfterLast) const {
  size_t capacity = 0;
  for (const auto& element : src.elements) {
    if (element->getTag() != TAG_PageLine) continue;
    const auto* block = static_cast<const PageLine&>(*element).getBlock();
    if (block && block->valid()) capacity += block->wordCount();
  }
  out.reserve(out.size() + capacity);

  uint16_t lineIndex = 0;
  bool pendingBreak = false;
  for (const auto& element : src.elements) {
    if (element->getTag() != TAG_PageLine) continue;
    const auto& line = static_cast<const PageLine&>(*element);
    const auto* block = line.getBlock();
    if (!block || !block->valid() || block->wordCount() == 0) continue;
    if (visible && renderer.isSdCardFont(fontId)) {
      const char* text = block->wordText(0);
      const uint16_t last = block->wordCount() - 1;
      const size_t len = block->wordText(last) + block->wordTextLen(last) + 1 - text;
      renderer.ensureSdCardFontReady(fontId, &text, &len, 1, false, false, 1);
    }
    for (uint16_t i = 0; i < block->wordCount(); ++i) {
      if (block->wordStartsParagraph(i)) pendingBreak = true;
      const char* text = block->wordText(i);
      const auto* start = reinterpret_cast<const unsigned char*>(text);
      const unsigned char* p = start;
      const unsigned char* hanStart = nullptr;
      const unsigned char* hanEnd = nullptr;
      uint32_t hanCp = 0;
      while (*p) {
        const unsigned char* before = p;
        const uint32_t cp = utf8NextCodepoint(&p);
        if (cp == 0) break;
        if (zh::isHan(cp) && !hanStart) {
          hanStart = before;
          hanEnd = p;
          hanCp = cp;
        }
      }
      if (!hanStart) {
        pendingBreak = true;
        continue;
      }
      if (hanStart != start) pendingBreak = true;  // leading punctuation, e.g. “这
      CharBox c;
      c.cp = hanCp;
      c.breakBefore = pendingBreak;
      c.source = block->wordSourceRange(i).start;
      pendingBreak = false;
      if (visible) {
        // Headings and other sized text use their own font.
        const int font = TextBlock::renderFontId(renderer, block->wordFontId(i, fontId), fontId);
        c.font = font;
        char buf[32];
        int prefixW = 0;
        const size_t prefixLen = std::min<size_t>(hanStart - start, sizeof(buf) - 1);
        if (prefixLen) {
          memcpy(buf, text, prefixLen);
          buf[prefixLen] = 0;
          prefixW = renderer.getTextAdvanceX(font, buf, EpdFontFamily::REGULAR, 0);
        }
        const size_t charLen = hanEnd - hanStart;
        memcpy(buf, hanStart, charLen);
        buf[charLen] = 0;
        c.charW = static_cast<int16_t>(renderer.getTextAdvanceX(font, buf, EpdFontFamily::REGULAR, 0));
        c.ruby = block->wordZhRuby(i);
        if (c.ruby)
          c.em = static_cast<int16_t>(renderer.getTextAdvanceX(font, zh::EM_PROBE, EpdFontFamily::REGULAR, 0));
        const bool underLine = zh::rubyUnderLine();
        const int extraW = c.ruby ? (underLine ? zh::rubyUnderExtraWidth(c.ruby, c.em) : zh::rubyWidth(c.em)) : 0;
        c.x =
            static_cast<int16_t>(marginLeft + line.xPos + block->wordXpos(i) + prefixW + (underLine ? extraW / 2 : 0));
        c.y = static_cast<int16_t>(marginTop + line.yPos);
        c.h = static_cast<int16_t>(renderer.getLineHeight(font));
        c.w = static_cast<int16_t>(c.charW + (underLine ? 0 : extraW));
        c.line = lineIndex;
      }
      out.push_back(c);
      if (*hanEnd) pendingBreak = true;  // trailing punctuation, e.g. 卡。
    }
    ++lineIndex;
  }
  breakAfterLast = pendingBreak;
  return true;
}

bool ZhLookupActivity::buildPage(const int index) {
  auto next = loadPage(index);
  if (!next) return false;
  std::vector<CharBox> cur;
  bool curBreakAfter = true;
  extractChars(*next, true, cur, curBreakAfter);

  // Context from the previous page: the tail of a run that continues here.
  std::vector<CharBox> tail;
  if (index > 0 && !cur.empty() && !cur.front().breakBefore) {
    if (auto prev = loadPage(index - 1)) {
      std::vector<CharBox> pv;
      bool pvBreakAfter = true;
      extractChars(*prev, false, pv, pvBreakAfter);
      if (!pvBreakAfter) {
        for (size_t k = pv.size(); k > 0 && tail.size() < CONTEXT_CHARS; --k) {
          tail.push_back(pv[k - 1]);
          if (pv[k - 1].breakBefore) break;
        }
        std::reverse(tail.begin(), tail.end());
        if (!tail.empty()) tail.front().breakBefore = true;
      }
    }
  }
  // Context from the next page: the head of a run continuing from here.
  std::vector<CharBox> head;
  if (index + 1 < pageCount && !cur.empty() && !curBreakAfter) {
    if (auto following = loadPage(index + 1)) {
      std::vector<CharBox> nx;
      bool nxBreakAfter = true;
      extractChars(*following, false, nx, nxBreakAfter);
      for (size_t k = 0; k < nx.size() && head.size() < CONTEXT_CHARS; ++k) {
        if (nx[k].breakBefore) break;
        head.push_back(nx[k]);
      }
    }
  }
  if (!cur.empty() && tail.empty()) cur.front().breakBefore = true;

  page = std::move(next);
  pageIndex = index;
  chars.clear();
  chars.reserve(tail.size() + cur.size() + head.size());
  chars.insert(chars.end(), tail.begin(), tail.end());
  chars.insert(chars.end(), cur.begin(), cur.end());
  chars.insert(chars.end(), head.begin(), head.end());
  firstOn = tail.size();
  endOn = firstOn + cur.size();
  cps.clear();
  cps.reserve(chars.size());
  for (const auto& c : chars) cps.push_back(c.cp);
  lineTotal = 0;
  for (size_t i = firstOn; i < endOn; ++i) lineTotal = std::max<uint16_t>(lineTotal, chars[i].line + 1);
  hanLines.clear();
  lineTops.assign(lineTotal, -1);
  for (size_t i = firstOn; i < endOn; ++i) {
    if (lineTops[chars[i].line] < 0) {
      lineTops[chars[i].line] = chars[i].y;
      hanLines.push_back(chars[i].line);
    }
  }
  segment();
  LOG_DBG("ZH", "lookup page %d: %u chars (+%u/%u context), %u words", index, static_cast<unsigned>(cur.size()),
          static_cast<unsigned>(tail.size()), static_cast<unsigned>(head.size()), static_cast<unsigned>(words.size()));
  return true;
}

size_t ZhLookupActivity::runEnd(const size_t i) const {
  size_t j = i + 1;
  while (j < chars.size() && !chars[j].breakBefore) ++j;
  return j;
}

void ZhLookupActivity::segment() {
  words.clear();
  words.reserve(chars.size());
  zh::Dict& dict = zh::sharedDict();
  size_t a = 0;
  while (a < chars.size()) {
    const size_t end = runEnd(a);
    while (a < end) {
      const size_t n = std::min(end - a, zh::MAX_RUN);
      const size_t base = a;
      const bool ok = zh::segmentRun(dict, cps.data() + base, n, [&](const zh::Segment& seg) {
        words.push_back(
            {static_cast<uint16_t>(base + seg.start), seg.len, static_cast<uint8_t>(seg.inDict ? 1 : 0), seg.rank});
      });
      if (!ok) {
        for (size_t k = 0; k < n; ++k) {
          words.push_back({static_cast<uint16_t>(base + k), 1, 0, zh::NO_RANK});
        }
      }
      a += n;
    }
  }
  std::vector<zh::JumpCandidate> candidates;
  candidates.reserve(words.size());
  for (size_t w = 0; w < words.size(); ++w) {
    if (wordVisible(words[w])) {
      candidates.push_back({static_cast<uint16_t>(w), words[w].rank, words[w].inDict});
    }
  }
  zh::buildJumpOrder(candidates, jumpOrder);
}

// ---------------------------------------------------------------------------
// Cursor

size_t ZhLookupActivity::cursorStart() const {
  if (charMode) return static_cast<size_t>(cursor);
  return words.empty() ? firstOn : words[cursor].first;
}

size_t ZhLookupActivity::cursorLen() const {
  if (charMode || words.empty()) return 1;
  return words[cursor].len;
}

int ZhLookupActivity::wordContaining(const size_t i) const {
  for (size_t w = 0; w < words.size(); ++w) {
    if (i >= words[w].first && i < static_cast<size_t>(words[w].first + words[w].len)) return static_cast<int>(w);
  }
  return 0;
}

void ZhLookupActivity::moveCursor(const int delta) {
  if (charMode) {
    const int next = cursor + delta;
    if (next < static_cast<int>(firstOn) || next >= static_cast<int>(endOn)) {
      flipPage(delta);
    } else {
      cursor = next;
    }
    return;
  }
  for (int w = cursor + delta; w >= 0 && w < static_cast<int>(words.size()); w += delta) {
    if (wordVisible(words[w])) {
      cursor = w;
      return;
    }
  }
  flipPage(delta);
}

void ZhLookupActivity::moveLine(const int delta) {
  if (endOn == firstOn) {
    flipPage(delta);
    return;
  }
  const size_t start = std::clamp(cursorStart(), firstOn, endOn - 1);
  const CharBox& cur = chars[start];
  // The next line that has Han characters, in the given direction.
  int target = -1;
  for (size_t k = 0; k < hanLines.size(); ++k) {
    if (hanLines[k] != cur.line) continue;
    const int t = static_cast<int>(k) + delta;
    if (t >= 0 && t < static_cast<int>(hanLines.size())) target = hanLines[t];
    break;
  }
  if (target < 0) {
    flipPage(delta);
    return;
  }
  int bestDist = INT_MAX;
  size_t best = start;
  for (size_t i = firstOn; i < endOn; ++i) {
    if (chars[i].line != target) continue;
    const int dist = std::abs(chars[i].x - cur.x);
    if (dist < bestDist) {
      bestDist = dist;
      best = i;
    }
  }
  cursor = charMode ? static_cast<int>(best) : wordContaining(best);
}

void ZhLookupActivity::flipPage(const int delta) {
  const int target = pageIndex + delta;
  if (target < 0 || target >= pageCount) return;
  if (!buildPage(target)) return;
  if (charMode) {
    cursor = static_cast<int>(endOn > firstOn ? (delta > 0 ? firstOn : endOn - 1) : firstOn);
    return;
  }
  cursor = 0;
  if (delta > 0) {
    // Skip a word that started on the previous page: it was the last one there.
    for (size_t w = 0; w < words.size(); ++w) {
      if (words[w].first >= firstOn && words[w].first < endOn) {
        cursor = static_cast<int>(w);
        break;
      }
    }
  } else {
    for (size_t w = words.size(); w > 0; --w) {
      if (wordVisible(words[w - 1])) {
        cursor = static_cast<int>(w - 1);
        break;
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Pop-up

void ZhLookupActivity::openPopup() {
  if (chars.empty()) return;
  focus = Focus::Popup;
  const size_t start = cursorStart();
  const size_t len = cursorLen();
  selStart = start;
  matchCount = zh::sharedDict().matchesAt(cps.data(), runEnd(start), start, matches, zh::MAX_MATCHES);
  // Word cursor: the word itself. Character cursor: every word starting at
  // this character, longest first (e.g. the second character of a four-character word).
  matchIndex = 0;
  for (int k = 0; k < matchCount && !charMode; ++k) {
    if (matches[k].len == len) matchIndex = k;
  }
  buildPopup();
}

void ZhLookupActivity::selectAt(const size_t start, const int index) {
  selStart = start;
  matchCount = zh::sharedDict().matchesAt(cps.data(), runEnd(start), start, matches, zh::MAX_MATCHES);
  matchIndex = index < 0 || index >= matchCount ? 0 : index;
  buildPopup();
}

void ZhLookupActivity::stepStart(const int delta) {
  const int s = static_cast<int>(selStart) + delta;
  if (s < static_cast<int>(firstOn) || s >= static_cast<int>(endOn)) return;
  selectAt(static_cast<size_t>(s), 0);
}

void ZhLookupActivity::wrapInto(const int font, const std::string& text, const int maxWidth, const int indent,
                                std::vector<std::string>& out) const {
  if (renderer.isSdCardFont(font) && !text.empty()) {
    renderer.ensureSdCardFontReady(font, text.c_str(), 1);
  }
  // Greedy wrap by codepoint; breaks at the last space unless that would leave
  // only the indent or a sense number ("2.") on the line.
  std::string cur;
  int curW = 0;
  size_t lastSpace = std::string::npos;
  const std::string indentText(indent, ' ');
  const int indentW = indent > 0 ? renderer.getTextAdvanceX(font, indentText.c_str(), EpdFontFamily::REGULAR, 0) : 0;
  const auto* p = reinterpret_cast<const unsigned char*>(text.c_str());
  while (*p) {
    const unsigned char* before = p;
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    char one[5] = {};
    memcpy(one, before, p - before);
    const int w = renderer.getTextAdvanceX(font, one, EpdFontFamily::REGULAR, 0);
    if (curW + w > maxWidth && !cur.empty()) {
      std::string carry;
      if (lastSpace != std::string::npos && lastSpace > static_cast<size_t>(indent) + 3) {
        carry = cur.substr(lastSpace + 1);
        cur.resize(lastSpace);
      }
      out.push_back(std::move(cur));
      cur = indentText + carry;
      curW = indentW + (carry.empty() ? 0 : renderer.getTextAdvanceX(font, carry.c_str(), EpdFontFamily::REGULAR, 0));
      lastSpace = std::string::npos;
    }
    if (cp == ' ' && curW > 0) lastSpace = cur.size();
    cur.append(reinterpret_cast<const char*>(before), p - before);
    curW += w;
  }
  if (!cur.empty()) out.push_back(std::move(cur));
}

void ZhLookupActivity::buildPopup() {
  lines.clear();
  readings.clear();
  popupPages.clear();
  popupPage = 0;
  const int textWidth = popupTextWidth();

  if (matchCount == 0) {
    Reading r;
    lines.push_back(tr(STR_ZH_NOT_IN_DICT));
    r.lineCount = 1;
    readings.push_back(std::move(r));
    popupPages.push_back({0, 0});
    fitPopupHeight();
    return;
  }
  const zh::WordMatch& m = matches[matchIndex];
  const size_t got = zh::sharedDict().readEntry(m.entryOff, entryBuf.get(), ENTRY_BUF_BYTES);
  if (got == 0) {
    fitPopupHeight();
    return;
  }
  zh::EntryReader entry(entryBuf.get(), got);
  readings.reserve(entry.count());
  zh::EntryReading er;
  for (int r = 0; entry.next(er); ++r) {
    Reading rd;
    rd.pinyin.assign(er.pinyin, er.pinyinLen);
    rd.trad.assign(er.trad, er.tradLen);
    std::copy(er.zhuyin, er.zhuyin + er.syllables, rd.zhuyin);
    rd.syllables = er.syllables;
    const size_t defLen = er.sensesLen;
    const char* defs = er.senses;

    // The title row (reader font) is drawn per page; the rest uses the small font.
    if (r == 0 && m.hsk) rd.hsk = m.hsk;
    rd.titleFont = titleFontFor(rd, textWidth, rd.tradOnPinyin);
    wrapInto(smallFont, rd.pinyin, tabWidth - 2 * POPUP_PAD, 0, rd.tabLines);
    rd.firstLine = static_cast<uint16_t>(lines.size());
    // Zhuyin is drawn beside the title's characters, like ruby in the book.
    // When 【trad】 overflows the headword row, place it beside the pinyin line.
    const std::string pinyinLine = rd.tradOnPinyin && !rd.trad.empty() ? rd.pinyin + " 【" + rd.trad + "】" : rd.pinyin;
    wrapInto(smallFont, pinyinLine, textWidth, 0, lines);
    int sense = 1;
    for (size_t s = 0; s < defLen;) {
      size_t e = s;
      while (e < defLen && defs[e] != '\x1f') ++e;
      wrapInto(smallFont, std::to_string(sense++) + ". " + std::string(defs + s, e - s), textWidth, 3, lines);
      s = e + 1;
    }
    rd.lineCount = static_cast<uint16_t>(lines.size() - rd.firstLine);
    for (size_t at = rd.firstLine; at < lines.size(); at += smallLinesPerPage) {
      popupPages.push_back({static_cast<uint8_t>(readings.size()), static_cast<uint16_t>(at)});
    }
    readings.push_back(std::move(rd));
  }
  if (popupPages.empty()) popupPages.push_back({0, 0});
  fitPopupHeight();
}

void ZhLookupActivity::fitPopupHeight() {
  // Shrink to the tallest page of this selection (tabs or text), so short
  // entries do not leave an empty box, without the height jumping between pages.
  int tabs = 0;
  for (const auto& r : readings) tabs += std::max<int>(1, r.tabLines.size()) * smallLineHeight + POPUP_PAD;
  int text = 0;
  for (const auto& pg : popupPages) {
    const Reading& rd = readings[pg.reading];
    const int pageLines = std::min<int>(smallLinesPerPage, rd.firstLine + rd.lineCount - pg.firstLine);
    text = std::max(text, titleHeight + POPUP_PAD / 2 + pageLines * smallLineHeight);
  }
  const int content = std::max(tabs, text);
  popupFit = std::min(popupHeight, content + 2 * (POPUP_PAD + POPUP_BORDER));
}

namespace {

struct PageWordRef {
  const TextBlock* block;
  uint16_t idx;
};

bool needsAsciiSpaceBetween(const char prev, const char next) {
  const auto p = static_cast<unsigned char>(prev);
  const auto n = static_cast<unsigned char>(next);
  if (p >= 0x80 || n >= 0x80) return false;
  const bool prevWordLike = std::isalnum(p) || p == '.' || p == ',' || p == ';' || p == ':' || p == '!' || p == '?' ||
                            p == ')' || p == ']' || p == '"' || p == '\'';
  const bool nextWordLike = std::isalnum(n) || n == '(' || n == '[' || n == '"';
  return prevWordLike && nextWordLike;
}

void appendBlockWord(std::string& dst, const char* text, const size_t len) {
  if (!text || len == 0) return;
  if (!dst.empty() && needsAsciiSpaceBetween(dst.back(), text[0])) {
    dst.push_back(' ');
  }
  dst.append(text, len);
}

void collectPageWords(const Page& src, std::vector<PageWordRef>& out) {
  out.clear();
  for (const auto& elem : src.elements) {
    if (!elem || elem->getTag() != TAG_PageLine) continue;
    const TextBlock* block = static_cast<const PageLine*>(elem.get())->getBlock();
    if (!block) continue;
    const uint16_t wc = block->wordCount();
    for (uint16_t i = 0; i < wc; ++i) {
      out.push_back({block, i});
    }
  }
}

void trimContextWindow(std::string& ctx, uint32_t& wordStart, uint32_t& wordEnd, const size_t maxBytes) {
  if (ctx.size() <= maxBytes) return;
  const size_t mid = (static_cast<size_t>(wordStart) + static_cast<size_t>(wordEnd)) / 2;
  size_t winStart = mid > maxBytes / 2 ? mid - maxBytes / 2 : 0;
  if (winStart > wordStart) winStart = wordStart;
  while (winStart < wordStart && (static_cast<unsigned char>(ctx[winStart]) & 0xC0) == 0x80) {
    ++winStart;
  }
  size_t winLen = std::min(ctx.size() - winStart, maxBytes);
  winLen = utf8SafeTruncateBuffer(ctx.data() + winStart, winLen);
  ctx = ctx.substr(winStart, winLen);
  wordStart -= static_cast<uint32_t>(winStart);
  wordEnd = static_cast<uint32_t>(std::min<size_t>(wordEnd - winStart, ctx.size()));
}

}  // namespace

bool ZhLookupActivity::buildVocabularyEntry(std::string& word, std::string& definition) const {
  if (matchCount == 0) return false;
  const zh::WordMatch& m = matches[matchIndex];
  if (selStart + m.len > chars.size()) return false;
  const size_t got = zh::sharedDict().readEntry(m.entryOff, entryBuf.get(), ENTRY_BUF_BYTES);
  if (got == 0) return false;

  word.clear();
  for (size_t i = selStart; i < selStart + m.len; ++i) utf8AppendCodepoint(cps[i], word);
  // Plain text, one reading after another:
  //   xué xí ㄒㄩㄝˊ ㄒㄧˊ 學習
  //   1. to learn
  definition.clear();
  if (m.hsk) definition += "HSK " + std::to_string(m.hsk) + "\n";
  zh::EntryReader entry(entryBuf.get(), got);
  zh::EntryReading er;
  while (entry.next(er)) {
    if (!definition.empty() && definition.back() != '\n') definition += '\n';
    definition.append(er.pinyin, er.pinyinLen);
    for (int s = 0; s < er.syllables; ++s) {
      definition += ' ';
      zh::appendZhuyin(definition, er.zhuyin[s]);
    }
    if (er.tradLen && word.compare(0, std::string::npos, er.trad, er.tradLen) != 0) {
      definition += ' ';
      definition.append(er.trad, er.tradLen);
    }
    int sense = 1;
    for (size_t s = 0; s < er.sensesLen;) {
      size_t e = s;
      while (e < er.sensesLen && er.senses[e] != '\x1f') ++e;
      definition += '\n' + std::to_string(sense++) + ". ";
      definition.append(er.senses + s, e - s);
      s = e + 1;
    }
  }
  return !word.empty() && !definition.empty();
}

bool ZhLookupActivity::extractParagraphContext(const int targetPageIndex, const uint32_t targetSource,
                                               const int wordChars, std::string& outContext, uint32_t& outWordStart,
                                               uint32_t& outWordLen) const {
  constexpr size_t MAX_CONTEXT_BYTES = 1024;
  outContext.clear();
  outWordStart = UINT32_MAX;
  outWordLen = 0;
  if (wordChars <= 0 || targetPageIndex < 0 || targetPageIndex >= pageCount) return false;

  std::unique_ptr<Page> loadedTarget;
  const Page* curPage = nullptr;
  if (targetPageIndex == pageIndex && page) {
    curPage = page.get();
  } else {
    loadedTarget = loadPage(targetPageIndex);
    curPage = loadedTarget.get();
  }
  if (!curPage) return false;

  std::vector<PageWordRef> curWords;
  collectPageWords(*curPage, curWords);
  if (curWords.empty()) return false;

  size_t targetFlat = curWords.size();
  for (size_t i = 0; i < curWords.size(); ++i) {
    if (targetSource != UINT32_MAX && curWords[i].block->wordSourceRange(curWords[i].idx).start == targetSource) {
      targetFlat = i;
      break;
    }
  }
  if (targetFlat == curWords.size()) return false;

  size_t pStart = targetFlat;
  while (pStart > 0 && !curWords[pStart].block->wordStartsParagraph(curWords[pStart].idx)) {
    --pStart;
  }
  const bool foundStart = curWords[pStart].block->wordStartsParagraph(curWords[pStart].idx);

  size_t pEnd = targetFlat + 1;
  while (pEnd < curWords.size() && !curWords[pEnd].block->wordStartsParagraph(curWords[pEnd].idx)) {
    ++pEnd;
  }
  const bool foundEnd = pEnd < curWords.size();

  std::string ctx;
  ctx.reserve(256);
  uint32_t wordStart = UINT32_MAX;
  uint32_t wordEnd = UINT32_MAX;
  int remainingHan = wordChars;

  const auto scanTokenHan = [&](const char* text, const size_t tokenBase, const bool isFirstToken) {
    const auto* p = reinterpret_cast<const unsigned char*>(text);
    const auto* base = p;
    while (*p && remainingHan > 0) {
      const unsigned char* before = p;
      const uint32_t cp = utf8NextCodepoint(&p);
      if (cp == 0) break;
      if (zh::isHan(cp)) {
        if (isFirstToken && wordStart == UINT32_MAX) {
          wordStart = static_cast<uint32_t>(tokenBase + static_cast<size_t>(before - base));
        }
        if (wordStart != UINT32_MAX) {
          --remainingHan;
          if (remainingHan == 0) {
            wordEnd = static_cast<uint32_t>(tokenBase + static_cast<size_t>(p - base));
          }
        }
      }
    }
  };

  for (size_t k = pStart; k < pEnd; ++k) {
    const char* text = curWords[k].block->wordText(curWords[k].idx);
    const size_t len = curWords[k].block->wordTextLen(curWords[k].idx);
    if (!ctx.empty() && len > 0 && needsAsciiSpaceBetween(ctx.back(), text[0])) {
      ctx.push_back(' ');
    }
    const size_t tokenBase = ctx.size();
    ctx.append(text, len);
    if (k == targetFlat) {
      scanTokenHan(text, tokenBase, true);
    } else if (k > targetFlat && remainingHan > 0) {
      scanTokenHan(text, tokenBase, false);
    }
  }

  // Release any extra loaded target page before loading neighbor pages to keep peak RAM low.
  loadedTarget.reset();
  curWords.clear();
  curWords.shrink_to_fit();

  if (!foundStart && targetPageIndex > 0) {
    if (auto prevPage = loadPage(targetPageIndex - 1)) {
      std::vector<PageWordRef> prevWords;
      collectPageWords(*prevPage, prevWords);
      if (!prevWords.empty()) {
        size_t s = prevWords.size() - 1;
        while (s > 0 && !prevWords[s].block->wordStartsParagraph(prevWords[s].idx)) {
          --s;
        }
        std::string prefix;
        for (size_t k = s; k < prevWords.size(); ++k) {
          appendBlockWord(prefix, prevWords[k].block->wordText(prevWords[k].idx),
                          prevWords[k].block->wordTextLen(prevWords[k].idx));
        }
        if (!prefix.empty()) {
          if (!ctx.empty() && needsAsciiSpaceBetween(prefix.back(), ctx.front())) {
            prefix.push_back(' ');
          }
          const uint32_t shift = static_cast<uint32_t>(prefix.size());
          if (wordStart != UINT32_MAX) wordStart += shift;
          if (wordEnd != UINT32_MAX) wordEnd += shift;
          prefix.append(ctx);
          ctx = std::move(prefix);
        }
      }
    }
  }

  if (!foundEnd && targetPageIndex + 1 < pageCount) {
    if (auto nextPage = loadPage(targetPageIndex + 1)) {
      std::vector<PageWordRef> nextWords;
      collectPageWords(*nextPage, nextWords);
      for (size_t k = 0; k < nextWords.size(); ++k) {
        if (nextWords[k].block->wordStartsParagraph(nextWords[k].idx)) break;
        const char* text = nextWords[k].block->wordText(nextWords[k].idx);
        const size_t len = nextWords[k].block->wordTextLen(nextWords[k].idx);
        if (!ctx.empty() && len > 0 && needsAsciiSpaceBetween(ctx.back(), text[0])) {
          ctx.push_back(' ');
        }
        const size_t tokenBase = ctx.size();
        ctx.append(text, len);
        if (remainingHan > 0) {
          scanTokenHan(text, tokenBase, false);
        }
      }
    }
  }

  if (ctx.empty() || wordStart == UINT32_MAX || wordEnd == UINT32_MAX || wordEnd <= wordStart) {
    return false;
  }
  trimContextWindow(ctx, wordStart, wordEnd, MAX_CONTEXT_BYTES);
  outContext = std::move(ctx);
  outWordStart = wordStart;
  outWordLen = wordEnd - wordStart;
  return outWordLen > 0 && outWordStart + outWordLen <= outContext.size();
}

void ZhLookupActivity::saveToVocabulary() {
  if (!vocabularyFor || !SETTINGS.vocabularyHistoryEnabled || matchCount == 0) return;
  const zh::WordMatch& m = matches[matchIndex];
  if (m.entryOff == lastSavedEntry) return;

  std::string word;
  std::string definition;
  if (!buildVocabularyEntry(word, definition)) return;

  // Context characters belong to the neighbouring pages.
  const int page = selStart < firstOn ? pageIndex - 1 : selStart >= endOn ? pageIndex + 1 : pageIndex;
  if (VocabularyStore::append(vocabularyFor(page, chars[selStart].source), word, word, definition, false)) {
    lastSavedEntry = m.entryOff;
  } else {
    LOG_ERR("VOCAB", "Could not save Chinese lookup");
  }
}

void ZhLookupActivity::saveClozeToVocabulary() {
  if (!vocabularyFor || matchCount == 0) return;
  const zh::WordMatch& m = matches[matchIndex];
  if (m.entryOff == clozeSavedEntry) return;

  std::string word;
  std::string definition;
  if (!buildVocabularyEntry(word, definition)) return;

  const int targetPage = selStart < firstOn ? pageIndex - 1 : selStart >= endOn ? pageIndex + 1 : pageIndex;
  VocabularyContext ctx = vocabularyFor(targetPage, chars[selStart].source);
  ctx.cloze = true;
  if (!extractParagraphContext(targetPage, chars[selStart].source, m.len, ctx.context, ctx.contextWordStart,
                               ctx.contextWordLen)) {
    // Fallback to the word itself if paragraph extraction fails (e.g. missing source offsets).
    ctx.context = word;
    ctx.contextWordStart = 0;
    ctx.contextWordLen = static_cast<uint32_t>(word.size());
  }
  if (VocabularyStore::append(ctx, word, word, definition, false)) {
    clozeSavedEntry = m.entryOff;
    lastSavedEntry = m.entryOff;
  } else {
    LOG_ERR("VOCAB", "Could not save Chinese Cloze");
  }
}

// Draws the preview in the frame being built, so a single press costs one
// panel refresh instead of a second one after the dwell.
void ZhLookupActivity::showPreviewNow() {
  if (!SETTINGS.zhLookupPreview) return;
  buildPreview();
  previewShown = true;
}

void ZhLookupActivity::buildPreview() {
  // DESIGN 4.4: every dictionary word starting at the cursor, longest first,
  // one line per reading in the small font: word, reading, first sense.
  previewLines.clear();
  const size_t start = cursorStart();
  if (start >= chars.size()) return;
  const int count = zh::sharedDict().matchesAt(cps.data(), runEnd(start), start, previewMatches, zh::MAX_MATCHES);
  const int width = renderer.getScreenWidth() - 2 * (POPUP_MARGIN + POPUP_BORDER + POPUP_PAD);
  std::vector<std::string> wrapped;
  const auto pushPreviewLine = [&](const std::string& line) {
    // Keep the first wrapped line only.
    wrapped.clear();
    wrapInto(smallFont, line, width, 0, wrapped);
    if (!wrapped.empty()) previewLines.push_back(wrapped.size() > 1 ? wrapped[0] + "…" : wrapped[0]);
  };
  for (int k = 0; k < count && static_cast<int>(previewLines.size()) < smallLinesPerPage; ++k) {
    std::string word;
    for (int c = 0; c < previewMatches[k].len; ++c) utf8AppendCodepoint(cps[start + c], word);
    const size_t got = zh::sharedDict().readEntry(previewMatches[k].entryOff, entryBuf.get(), ENTRY_BUF_BYTES);
    zh::EntryReader entry(entryBuf.get(), got);
    zh::EntryReading er;
    bool hasReading = false;
    while (static_cast<int>(previewLines.size()) < smallLinesPerPage && entry.next(er)) {
      hasReading = true;
      std::string line = word;
      if (er.pinyinLen > 0) {
        line += "  ";
        line.append(er.pinyin, er.pinyinLen);
      }
      size_t e = 0;
      while (e < er.sensesLen && er.senses[e] != '\x1f') ++e;
      if (e > 0) {
        line += "  ";
        line.append(er.senses, e);
      }
      pushPreviewLine(line);
    }
    if (!hasReading) {
      pushPreviewLine(word);
    }
  }
}

// ---------------------------------------------------------------------------
// Jump mode (2-press 4-column button-slice jump to rarest words)

void ZhLookupActivity::startJump() {
  if (jumpOrder.empty()) return;
  jumpReturn = focus == Focus::Jump ? Focus::Cursor : focus;
  jumpBatch.load(jumpOrder, 0);
  if (jumpBatch.count == 1) {
    const uint16_t w = jumpBatch.targets[0];
    cursor = charMode ? static_cast<int>(std::max<size_t>(words[w].first, firstOn)) : static_cast<int>(w);
    jumpBatch.clear();
    focus = Focus::Cursor;
    return;
  }
  focus = Focus::Jump;
}

void ZhLookupActivity::nextJumpBatch() {
  if (jumpOrder.empty()) return;
  jumpBatch.nextBatch(jumpOrder);
}

void ZhLookupActivity::pickJump(const uint8_t col) {
  const int picked = jumpBatch.pick(col);
  if (picked < 0) return;  // PICK_NOOP or PICK_NARROWED
  const uint16_t w = static_cast<uint16_t>(picked);
  cursor = charMode ? static_cast<int>(std::max<size_t>(words[w].first, firstOn)) : static_cast<int>(w);
  jumpBatch.clear();
  focus = Focus::Cursor;
}

void ZhLookupActivity::undoJump() {
  if (!jumpBatch.undo(jumpOrder)) {
    cancelJump();
  }
}

void ZhLookupActivity::cancelJump() {
  jumpBatch.clear();
  focus = jumpReturn;
}

// ---------------------------------------------------------------------------
// Drawing

void ZhLookupActivity::drawHighlight(const size_t first, const size_t len) {
  for (size_t k = first; k < first + len && k < chars.size(); ++k) {
    if (!onScreen(k)) continue;
    const CharBox& c = chars[k];
    renderer.fillRect(c.x, c.y, c.w, c.h, true);
    char buf[5] = {};
    utf8AppendCodepoint(buf, c.cp);
    renderer.drawText(c.font, c.x, c.y, buf, false);
    if (c.ruby && !zh::rubyUnderLine()) {
      const int rx = c.x + c.charW;
      zh::forEachRubyPixel(c.ruby, c.em, c.h, [&](int px, int py) { renderer.drawPixel(rx + px, c.y + py, false); });
    }
  }
}

int ZhLookupActivity::popupTextWidth() const {
  return renderer.getScreenWidth() - 2 * (POPUP_MARGIN + POPUP_BORDER + POPUP_PAD) - tabWidth - POPUP_PAD;
}

int ZhLookupActivity::popupTop(const int height) const {
  const int screenH = renderer.getScreenHeight();
  if (endOn == firstOn) return 0;
  const size_t s = std::clamp(focus == Focus::Popup ? selStart : cursorStart(), firstOn, endOn - 1);
  const CharBox& sel = chars[s];
  // Below the selection in the top half, above it otherwise; never over it.
  const int underH = zh::rubyUnderLine() ? zh::rubyUnderHeight(sel.em ? sel.em : sel.h) : 0;
  const int y = sel.y + sel.h / 2 < screenH / 2 ? sel.y + sel.h + underH + 6 : sel.y - 6 - height;
  return std::clamp(y, 0, screenH - height);
}

void ZhLookupActivity::drawPreview() {
  if (previewLines.empty()) return;
  const int w = renderer.getScreenWidth() - 2 * POPUP_MARGIN;
  const int h = static_cast<int>(previewLines.size()) * smallLineHeight + 2 * (POPUP_PAD + POPUP_BORDER);
  const int x = POPUP_MARGIN;
  const int y = popupTop(h);
  renderer.fillRect(x, y, w, h, false);
  // Preview: double hairline (DESIGN 4.3).
  renderer.drawRect(x, y, w, h, true);
  renderer.drawRect(x + 3, y + 3, w - 6, h - 6, true);
  int ty = y + POPUP_BORDER + POPUP_PAD;
  for (const auto& line : previewLines) {
    renderer.drawText(smallFont, x + POPUP_BORDER + POPUP_PAD, ty, line.c_str(), true);
    ty += smallLineHeight;
  }
}

void ZhLookupActivity::drawPopup() {
  const int w = renderer.getScreenWidth() - 2 * POPUP_MARGIN;
  const int h = popupFit;
  const int x = POPUP_MARGIN;
  const int y = popupTop(h);
  // Focused pop-up: 4 px border (DESIGN 4.3).
  renderer.fillRect(x, y, w, h, true);
  renderer.fillRect(x + POPUP_BORDER, y + POPUP_BORDER, w - 2 * POPUP_BORDER, h - 2 * POPUP_BORDER, false);
  if (popupPages.empty() || readings.empty()) return;
  const PopupPage& pg = popupPages[std::min<size_t>(popupPage, popupPages.size() - 1)];
  const int innerY = y + POPUP_BORDER + POPUP_PAD;
  const int innerBottom = y + h - POPUP_BORDER - POPUP_PAD;

  // Reading tabs down the left, each wrapping its full pinyin in the small
  // font; the current one inverted. Scroll so the current tab is visible.
  const int tabX = x + POPUP_BORDER;
  const auto tabHeight = [&](const Reading& r) {
    return std::max<int>(1, r.tabLines.size()) * smallLineHeight + POPUP_PAD;
  };
  int firstTab = 0;
  for (;;) {
    int used = 0;
    for (int r = firstTab; r <= pg.reading; ++r) used += tabHeight(readings[r]);
    if (used <= innerBottom - innerY || firstTab == pg.reading) break;
    ++firstTab;
  }
  int ty = innerY - POPUP_PAD / 2;
  for (int r = firstTab; r < static_cast<int>(readings.size()); ++r) {
    const int th = tabHeight(readings[r]);
    if (ty + th > innerBottom + POPUP_PAD) break;
    const bool current = r == pg.reading;
    if (current) renderer.fillRect(tabX, ty, tabWidth, th, true);
    int ly = ty + POPUP_PAD / 2;
    for (const auto& line : readings[r].tabLines) {
      renderer.drawText(smallFont, tabX + POPUP_PAD, ly, line.c_str(), !current);
      ly += smallLineHeight;
    }
    ty += th;
    if (!current) renderer.drawLine(tabX, ty - 1, tabX + tabWidth - 1, ty - 1, true);
  }
  renderer.drawLine(tabX + tabWidth, y + POPUP_BORDER, tabX + tabWidth, y + h - POPUP_BORDER - 1, 2, true);

  // Right pane: the title in the reader font, then this page in the small font.
  const Reading& rd = readings[pg.reading];
  const int textX = tabX + tabWidth + POPUP_PAD;
  // Each character followed by its zhuyin column (as ruby in the book), then
  // the traditional form and HSK band: in the large headword font when the
  // whole row fits, else the reader font, else the small font.
  const int titleFont = rd.titleFont ? rd.titleFont : smallFont;
  const int titleLine = renderer.getLineHeight(titleFont);
  const int titleY = innerY + (titleHeight - titleLine) / 2;
  int tx = textX;
  const int wordLen = matchCount > 0 ? matches[matchIndex].len : 1;
  const int em = renderer.getTextAdvanceX(titleFont, zh::EM_PROBE, EpdFontFamily::REGULAR, 0);
  for (int k = 0; k < wordLen && selStart + k < cps.size(); ++k) {
    char ch[5] = {};
    utf8AppendCodepoint(ch, cps[selStart + k]);
    const int chFont = titleCharFont(titleFont, ch);
    // A fallback character sits on the same baseline as its neighbours.
    const int chY = titleY + renderer.getFontAscenderSize(titleFont) - renderer.getFontAscenderSize(chFont);
    renderer.drawText(chFont, tx, chY, ch, true);
    tx += renderer.getTextAdvanceX(chFont, ch, EpdFontFamily::REGULAR, 0);
    if (k < rd.syllables && rd.zhuyin[k]) {
      const int rx = tx;
      zh::forEachRubyPixel(rd.zhuyin[k], em, titleLine,
                           [&](int px, int py) { renderer.drawPixel(rx + px, titleY + py); });
      tx += zh::rubyWidth(em);
    }
  }
  if (!rd.trad.empty() && !rd.tradOnPinyin) {
    const std::string trad = "【" + rd.trad + "】";
    renderer.drawText(titleFont, tx, titleY, trad.c_str(), true);
    tx += renderer.getTextAdvanceX(titleFont, trad.c_str(), EpdFontFamily::REGULAR, 0);
  }
  if (rd.hsk) {
    char hsk[8];
    snprintf(hsk, sizeof(hsk), "HSK%d", rd.hsk);
    renderer.drawText(smallFont, tx + POPUP_PAD, innerY + (titleHeight - smallLineHeight) / 2, hsk, true);
  }
  const size_t to = std::min<size_t>({static_cast<size_t>(rd.firstLine + rd.lineCount),
                                      static_cast<size_t>(pg.firstLine + smallLinesPerPage), lines.size()});
  int ly = innerY + titleHeight + POPUP_PAD / 2;
  for (size_t k = pg.firstLine; k < to; ++k) {
    renderer.drawText(smallFont, textX, ly, lines[k].c_str(), true);
    ly += smallLineHeight;
  }
  // Saved Cloze badge on the bottom-left border.
  if (matchCount > 0 && clozeSavedEntry == matches[matchIndex].entryOff) {
    const char* badge = " Cloze ";
    const int bw = renderer.getTextWidth(SMALL_FONT_ID, badge);
    const int bh = renderer.getLineHeight(SMALL_FONT_ID);
    const int bx = x + 12;
    const int by = y + h - bh / 2 - 2;
    renderer.fillRect(bx, by, bw, bh, true);
    renderer.drawText(SMALL_FONT_ID, bx, by, badge, false);
  }
  // Page position on the bottom border.
  if (popupPages.size() > 1) {
    char pos[16];
    snprintf(pos, sizeof(pos), " %d/%d ", popupPage + 1, static_cast<int>(popupPages.size()));
    const int pw = renderer.getTextWidth(SMALL_FONT_ID, pos);
    const int ph = renderer.getLineHeight(SMALL_FONT_ID);
    const int px = x + w - pw - 12;
    const int py = y + h - ph / 2 - 2;
    renderer.fillRect(px, py, pw, ph, false);
    renderer.drawText(SMALL_FONT_ID, px, py, pos, true);
  }
}

void ZhLookupActivity::drawJump() {
  if (jumpBatch.count == 0) return;
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int barTop = screenH - UITheme::getInstance().getMetrics().buttonHintsHeight - 4;
  const bool underRuby = zh::rubyUnderLine();

  for (uint8_t i = 0; i < jumpBatch.count; ++i) {
    const auto code = jumpBatch.codeFor(i);
    if (jumpBatch.firstPress >= 0 && code.col1 != static_cast<uint8_t>(jumpBatch.firstPress)) continue;

    const Word& w = words[jumpBatch.targets[i]];
    const size_t anchorIdx = std::max<size_t>(w.first, firstOn);
    if (anchorIdx >= endOn) continue;
    const CharBox& c = chars[anchorIdx];

    int sw = std::clamp<int>(c.charW, 24, 36);
    sw = (sw / 4) * 4;
    const int rowH = (c.h >= 28) ? 3 : 2;
    const int totalH = code.slices * (rowH + 1) + 1;

    int sx = c.x;
    if (sx < 2) sx = 2;
    if (sx + sw > screenW - 2) sx = screenW - 2 - sw;

    // Under-character ruby mode reserves dedicated space below each line;
    // otherwise sit flush above the next line, borrowing 1-3px from the char bottom.
    int sy = underRuby ? (c.y + c.h + 1) : (c.y + c.h - (rowH >= 3 ? 3 : 1));
    if (sy + totalH > barTop) sy = barTop - totalH;
    if (sy < 1) sy = 1;

    // 1px white halo + 1px black outer frame, joined rows with shared 1px divider.
    renderer.fillRect(sx - 1, sy - 1, sw + 2, totalH + 2, false);
    renderer.drawRect(sx, sy, sw, totalH, true);

    const int cellW = sw / 4;
    for (uint8_t r = 0; r < code.slices; ++r) {
      const int ry = sy + 1 + r * (rowH + 1);
      if (r + 1 < code.slices) {
        renderer.drawLine(sx, ry + rowH, sx + sw - 1, ry + rowH, true);
      }
      if (r == 0 && jumpBatch.firstPress >= 0) {
        // Completed first press: fill the entire top slice solid black.
        renderer.fillRect(sx + 1, ry, sw - 2, rowH, true);
      } else {
        const uint8_t activeCol = (r == 0) ? code.col1 : code.col2;
        for (uint8_t col = 0; col < 4; ++col) {
          const int cx = sx + col * cellW;
          const int cw = (col == 3) ? (sw - col * cellW) : cellW;
          if (col > 0) renderer.drawLine(cx, ry, cx, ry + rowH - 1, true);
          if (col == activeCol) renderer.fillRect(cx, ry, cw, rowH, true);
        }
      }
    }
  }
}

void ZhLookupActivity::drawJumpButtonHints() {
  if (mappedInput.hasTouch()) return;
  const auto labels = mappedInput.mapLabels("0", "1", "2", "3");

  const GfxRenderer::Orientation orig = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  const int pageH = renderer.getScreenHeight();
  const int btnH = UITheme::getInstance().getMetrics().buttonHintsHeight;
  constexpr int btnW = 80;
  constexpr int cornerR = 8;
  constexpr int narrowPos[] = {58, 146, 254, 342};
  constexpr int widePos[] = {65, 157, 291, 383};
  const int* pos = renderer.getScreenWidth() >= 528 ? widePos : narrowPos;
  const char* slots[] = {labels.btn1, labels.btn2, labels.btn3, labels.btn4};

  constexpr int iconW = 48;
  constexpr int iconH = 10;
  constexpr int cellW = iconW / 4;
  for (int i = 0; i < 4; ++i) {
    if (!slots[i] || slots[i][0] < '0' || slots[i][0] > '3') continue;
    const int activeCol = slots[i][0] - '0';
    const int bx = pos[i];
    const int by = pageH - btnH;
    renderer.fillRoundedRect(bx, by, btnW, btnH, cornerR, Color::White);
    renderer.drawRoundedRect(bx, by, btnW, btnH, 1, cornerR, true, true, false, false, true);
    const int ix = bx + (btnW - iconW) / 2;
    const int iy = by + (btnH - iconH) / 2;
    renderer.fillRect(ix, iy, iconW, iconH, false);
    renderer.drawRect(ix, iy, iconW, iconH, true);
    for (int col = 0; col < 4; ++col) {
      const int cx = ix + col * cellW;
      if (col > 0) renderer.drawLine(cx, iy, cx, iy + iconH - 1, true);
      if (col == activeCol) renderer.fillRect(cx, iy, cellW, iconH, true);
    }
  }
  renderer.setOrientation(orig);
}

void ZhLookupActivity::drawFrame() {
  renderer.clearScreen();
  page->render(renderer, fontId, marginLeft, marginTop);
  switch (focus) {
    case Focus::Cursor:
      drawHighlight(cursorStart(), cursorLen());
      if (previewShown) drawPreview();
      break;
    case Focus::Popup:
      drawHighlight(selStart, matchCount > 0 ? matches[matchIndex].len : 1);
      drawPopup();
      break;
    case Focus::Jump:
      drawJump();
      break;
  }
  const char* b1 = tr(STR_BACK);
  const char* b2 = tr(STR_LOOKUP);
  const char* b3 = charMode ? tr(STR_ZH_CHAR) : tr(STR_ZH_WORD);
  const char* b4 = ">";
  if (focus == Focus::Jump) {
    drawJumpButtonHints();
    return;
  }
  if (focus == Focus::Popup) {
    if (matchCount > 1) {
      b2 = tr(STR_ZH_SHORTER);
    } else if (matchCount == 1) {
      b2 = clozeSavedEntry == matches[matchIndex].entryOff ? "Saved" : "Cloze";
    }
    b3 = "<";
  }
  const auto labels = mappedInput.mapDirectionalLabels(b1, b2, b3, b4, tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void ZhLookupActivity::render(RenderLock&& lock) {
  if (!ready) return;
  if (auto* fcm = renderer.getFontCacheManager()) {
    auto scope = fcm->createPrewarmScope();
    drawFrame();
    scope.endScanAndPrewarm();
    drawFrame();
  } else {
    drawFrame();
  }
  // The frame is in the buffer: let input keep moving the cursor during the
  // panel refresh (~380 ms on the X3). Presses made meanwhile are drawn as one
  // frame when it finishes, so a held button sweeps several words per refresh.
  const bool hadPreview = previewShown;
  lock.unlock();
  LOG_DBG("ZH", "lookup refresh%s", hadPreview ? " (with preview)" : "");
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

// ---------------------------------------------------------------------------
// Input

bool ZhLookupActivity::repeatDue(Key& key, const unsigned long now) {
  if (!key.down) return false;
  const unsigned long held = now - key.since;
  if (held < REPEAT_FIRST_MS) return false;
  const unsigned long interval = held < REPEAT_FAST_AFTER_MS ? REPEAT_MS : REPEAT_FAST_MS;
  if (key.lastRepeat != key.since && now - key.lastRepeat < interval) return false;
  key.lastRepeat = now;
  return true;
}

void ZhLookupActivity::loop() {
  if (!ready) return;
  handleInput();
  // Only reached after a held-button sweep, which skips the in-frame preview.
  if (SETTINGS.zhLookupPreview && focus == Focus::Cursor && !previewShown && millis() - lastMove >= PREVIEW_DWELL_MS) {
    {
      RenderLock lock;
      buildPreview();
      previewShown = true;
    }
    requestUpdate();
  }
}

void ZhLookupActivity::handleInput() {
  using B = MappedInputManager::Button;
  const unsigned long now = millis();
  enum Event : uint8_t { NONE, PRESS, REPEAT, RELEASE_SHORT, HOLD };
  // Edges come from the input manager, so short taps are never missed; holds
  // and repeats come from the level.
  const auto update = [&](Key& key, const bool pressedEdge, const bool releasedEdge, const bool level,
                          const bool repeats) -> Event {
    if ((pressedEdge && !(key.down && key.longFired)) || (level && !key.down)) {
      key.down = true;
      key.longFired = false;
      key.since = now;
      key.lastRepeat = now;
      return PRESS;
    }
    if (releasedEdge || (!level && key.down)) {
      const bool wasLong = key.longFired;
      key.down = false;
      return wasLong ? NONE : RELEASE_SHORT;
    }
    if (!key.down || key.longFired) return NONE;
    if (repeats) return repeatDue(key, now) ? REPEAT : NONE;
    if (now - key.since >= HOLD_MS) {
      key.longFired = true;
      return HOLD;
    }
    return NONE;
  };
  const auto edges = [&](Key& key, B a, B b, bool repeats) {
    return update(key, mappedInput.wasPressed(a) || mappedInput.wasPressed(b),
                  mappedInput.wasReleased(a) || mappedInput.wasReleased(b),
                  mappedInput.isPressed(a) || mappedInput.isPressed(b), repeats);
  };
  const bool inJump = focus == Focus::Jump;
  const B jumpB3 = mappedInput.isNavDirectionSwapped() ? B::Right : B::Left;
  const B jumpB4 = mappedInput.isNavDirectionSwapped() ? B::Left : B::Right;
  const B jumpUp = mappedInput.areSidePageButtonsSwapped() ? B::Down : B::Up;
  const B jumpDn = mappedInput.areSidePageButtonsSwapped() ? B::Up : B::Down;
  const Event left = edges(keyLeft, inJump ? jumpB3 : B::ScreenLeft, inJump ? jumpB3 : B::ScreenLeft, !inJump);
  const Event right = edges(keyRight, inJump ? jumpB4 : B::ScreenRight, inJump ? jumpB4 : B::ScreenRight, !inJump);
  // Side buttons only: NavNext/NavPrevious also include the front ◀ ▶.
  const Event up = edges(keyUp, inJump ? jumpUp : B::ScreenUp, inJump ? jumpUp : B::ScreenUp, !inJump);
  const Event down = edges(keyDown, inJump ? jumpDn : B::ScreenDown, inJump ? jumpDn : B::ScreenDown, !inJump);
  const Event confirm = edges(keyConfirm, B::Confirm, B::Confirm, false);
  const Event back = edges(keyBack, B::Back, B::Back, false);
  const auto step = [](const Event e) { return e == PRESS || e == REPEAT; };
  // A press that changes focus must not also act on its release.
  const auto consume = [](Key& key) { key.longFired = true; };

  bool changed = false;
  bool exit = false;
  bool save = false;
  bool saveCloze = false;
  {
    RenderLock lock;
    const Focus wasFocus = focus;
    switch (focus) {
      case Focus::Cursor:
        if (step(left)) moveCursor(-1), changed = true;
        if (step(right)) moveCursor(1), changed = true;
        if (step(up)) moveLine(-1), changed = true;
        if (step(down)) moveLine(1), changed = true;
        // Confirm and Back act on release here, because holding them does something else.
        if (confirm == RELEASE_SHORT) openPopup(), changed = true;
        if (confirm == HOLD) startJump(), changed = true;
        if (back == HOLD) {
          // Toggle the word / character cursor, keeping the position.
          const size_t start = endOn > firstOn ? std::clamp(cursorStart(), firstOn, endOn - 1) : firstOn;
          charMode = !charMode;
          cursor = charMode ? static_cast<int>(start) : wordContaining(start);
          changed = true;
        }
        if (back == RELEASE_SHORT) exit = true;
        break;
      case Focus::Popup:
        if (step(left) && popupPage > 0) --popupPage, changed = true;
        if (step(right) && popupPage + 1 < static_cast<int>(popupPages.size())) ++popupPage, changed = true;
        if (step(up)) stepStart(-1), changed = true;
        if (step(down)) stepStart(1), changed = true;
        if (confirm == RELEASE_SHORT && matchCount > 1) {
          matchIndex = (matchIndex + 1) % matchCount;
          buildPopup();
          changed = true;
        }
        if (confirm == HOLD && matchCount > 0) {
          saveCloze = true;
          changed = true;
        }
        if (back == PRESS) {
          consume(keyBack);
          save = true;
          focus = Focus::Cursor;
          cursor = charMode ? static_cast<int>(selStart) : wordContaining(selStart);
          changed = true;
        }
        break;
      case Focus::Jump:
        // Back, Confirm, ◀, ▶ pick columns 0..3; holding Confirm cycles to the next 16 rarest words.
        if (back == PRESS) consume(keyBack), pickJump(0), changed = true;
        if (confirm == RELEASE_SHORT) pickJump(1), changed = true;
        if (confirm == HOLD) nextJumpBatch(), changed = true;
        if (left == PRESS) consume(keyLeft), pickJump(2), changed = true;
        if (right == PRESS) consume(keyRight), pickJump(3), changed = true;
        if (up == PRESS) consume(keyUp), undoJump(), changed = true;
        if (down == PRESS) consume(keyDown), cancelJump(), changed = true;
        break;
    }
    if (focus != wasFocus) {
      // Suppress any held button across the focus switch (including remapped Jump
      // buttons and post-refresh repeats) until the physical button is released.
      const bool nowInJump = focus == Focus::Jump;
      const auto consumeHeld = [&](Key& key, const B btn) {
        key.longFired = true;
        if (mappedInput.isPressed(btn)) {
          key.down = true;
        }
      };
      consumeHeld(keyLeft, nowInJump ? jumpB3 : B::ScreenLeft);
      consumeHeld(keyRight, nowInJump ? jumpB4 : B::ScreenRight);
      consumeHeld(keyUp, nowInJump ? jumpUp : B::ScreenUp);
      consumeHeld(keyDown, nowInJump ? jumpDn : B::ScreenDown);
      consumeHeld(keyConfirm, B::Confirm);
      consumeHeld(keyBack, B::Back);
    }
    if (changed) {
      lastMove = now;
      previewShown = false;
      const bool sweeping = left == REPEAT || right == REPEAT || up == REPEAT || down == REPEAT;
      if (focus == Focus::Cursor && !sweeping) showPreviewNow();
    }
  }
  if (exit) {
    cancel();
    return;
  }
  if (saveCloze) saveClozeToVocabulary();  // save before redraw so the Cloze badge renders on this frame
  if (changed) requestUpdate();
  if (save) saveToVocabulary();  // after the redraw request: the SD write must not delay it
}
