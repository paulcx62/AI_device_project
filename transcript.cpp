// ============================================================
//  transcript.cpp
// ============================================================

#include "transcript.h"
#include "board.h"

// Text size 2 is 12px per character, so 320px fits ~26. Size 1 was
// technically readable but not at arm's length on a handheld.
static const uint8_t LINE_CHARS = 25;
static const uint8_t MAX_LINES  = 40;   // ~2KB, scrolls beyond that

static char lines[MAX_LINES][LINE_CHARS + 1];
static uint8_t lineCount = 0;
static uint8_t cursor = 0;              // chars used on the current line
static bool dirty = true;
static bool started = false;

static void pushLine() {
  if (lineCount < MAX_LINES) {
    lineCount++;
  } else {
    // Scroll: drop the oldest. memmove rather than a ring index
    // because rendering wants them in order and 40 lines is cheap.
    memmove(lines[0], lines[1], (MAX_LINES - 1) * (LINE_CHARS + 1));
  }
  cursor = 0;
  lines[lineCount - 1][0] = '\0';
}

bool transcriptBegin() {
  transcriptClear();
  started = true;
  return true;
}

void transcriptClear() {
  lineCount = 0;
  cursor = 0;
  dirty = true;
  pushLine();
}

void transcriptNewEntry() {
  if (lineCount && lines[lineCount - 1][0] != '\0') {
    pushLine();      // blank separator only if there is something above
    pushLine();
  }
  dirty = true;
}

bool transcriptHasContent() {
  return lineCount > 1 || lines[0][0] != '\0';
}

bool transcriptDirty() {
  bool d = dirty;
  dirty = false;
  return d;
}

// Append one character, wrapping at the last space so words stay
// whole. Without the backtrack, wrapping mid-word makes streamed
// text much harder to read.
static void appendChar(char c) {
  if (!started) return;

  if (c == '\n') { pushLine(); return; }
  if (c == '\r') return;

  // The API escapes newlines in transcript text; treat a literal
  // backslash-n as a break rather than printing it.
  if (cursor > 0 && c == 'n' && lines[lineCount - 1][cursor - 1] == '\\') {
    lines[lineCount - 1][cursor - 1] = '\0';
    cursor--;
    pushLine();
    return;
  }

  if (cursor >= LINE_CHARS) {
    char* line = lines[lineCount - 1];
    int brk = -1;
    for (int i = cursor - 1; i > 0 && i > (int)cursor - 12; i--) {
      if (line[i] == ' ') { brk = i; break; }
    }

    if (brk > 0) {
      char carry[LINE_CHARS + 1];
      size_t carryLen = cursor - brk - 1;
      memcpy(carry, line + brk + 1, carryLen);
      carry[carryLen] = '\0';
      line[brk] = '\0';
      pushLine();
      memcpy(lines[lineCount - 1], carry, carryLen + 1);
      cursor = carryLen;
    } else {
      pushLine();     // one very long word; hard break
    }
  }

  lines[lineCount - 1][cursor++] = c;
  lines[lineCount - 1][cursor] = '\0';
}

void transcriptAppend(const char* text, size_t len) {
  for (size_t i = 0; i < len; i++) appendChar(text[i]);
  dirty = true;
}

void transcriptRender(int x, int y, int w, int h) {
  auto& lcd = boardDisplay();

  lcd.setTextSize(2);
  const int lineHeight = 20;
  int visible = h / lineHeight;
  if (visible < 1) return;

  lcd.fillRect(x, y, w, h, TFT_BLACK);

  // Show the most recent lines - the newest text is what matters.
  int first = lineCount > visible ? lineCount - visible : 0;
  lcd.setTextDatum(top_left);

  for (int i = first; i < lineCount; i++) {
    // Fade older lines so the eye lands on the newest.
    // Fade gently - older lines should still be comfortably readable,
    // just not competing with the newest for attention.
    int age = lineCount - 1 - i;
    uint16_t colour;
    if (age == 0)      colour = lcd.color565(245, 248, 252);
    else if (age < 3)  colour = lcd.color565(205, 214, 224);
    else               colour = lcd.color565(170, 180, 192);

    lcd.setTextColor(colour, TFT_BLACK);
    lcd.drawString(lines[i], x + 4, y + (i - first) * lineHeight);
  }

  lcd.setTextSize(2);
}
