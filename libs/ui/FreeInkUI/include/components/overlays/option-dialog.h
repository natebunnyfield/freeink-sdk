#pragma once

#include "../../FreeInkUICore.h"
#include "../controls/button.h"

namespace freeink {
namespace ui {

struct DialogOption {
  const char* label = nullptr;
  ActionId action = NO_ACTION;
  int16_t value = 0;
  State state = StateNormal;
  bool enabled = true;
};

struct OptionDialogProps {
  // Three optional text slots, top to bottom: a small caption ("Skip this
  // event?"), a prominent multi-line headline (an event or book title), and a
  // body line (a time range, a detail). Each renders with its own style and
  // honors that style's alignment and maxLines.
  const char* title = nullptr;
  const char* headline = nullptr;
  const char* message = nullptr;
  const DialogOption* options = nullptr;
  uint8_t optionCount = 0;
  TextStyle titleText{};
  TextStyle headlineText{};
  TextStyle messageText{};
  TextStyle buttonText{};
  StyleSet styles{};        // dialog panel
  StyleSet buttonStyles{};  // option buttons
  Insets padding{12, 16, 12, 16};
  int16_t buttonHeight = 44;
  int16_t gap = 8;
  uint16_t inputMask = InputDefault | InputPrev | InputNext;
  // Stack options vertically (one per row) instead of in one bottom row;
  // better for narrow portrait panels or more than three options.
  bool verticalOptions = false;
  // Vertical options only: show visibleOptions of them, starting at
  // firstOption, with a scroll bar beside them; 0 shows all. The caller moves
  // firstOption to keep the selected option in view.
  uint8_t firstOption = 0;
  uint8_t visibleOptions = 0;
  // Dim everything behind the dialog with a dither so stale chrome reads as
  // inactive on e-paper.
  bool dimBackground = false;
};

// How many options optionDialog draws, and the first one, for a vertical
// window; every option otherwise.
inline uint8_t optionDialogShownCount(const OptionDialogProps& props) {
  if (!props.verticalOptions || props.visibleOptions == 0 || props.visibleOptions >= props.optionCount) {
    return props.optionCount;
  }
  return props.visibleOptions;
}

inline uint8_t optionDialogFirstShown(const OptionDialogProps& props) {
  const uint8_t last = static_cast<uint8_t>(props.optionCount - optionDialogShownCount(props));
  return props.firstOption < last ? props.firstOption : last;
}

// Panel height optionDialog needs at the given width — thin sugar over
// measureWrappedText so callers size the dialog instead of guessing:
//
//   const int16_t h = optionDialogHeight(ui.target(), props, 340);
//   optionDialog(ui, centeredRect(ui.safeRect(), {340, h}), props);
inline int16_t optionDialogHeight(const DrawTarget& target, const OptionDialogProps& props, const int16_t width) {
  const int16_t contentW = static_cast<int16_t>(width - props.padding.left - props.padding.right);
  int16_t height = static_cast<int16_t>(props.padding.top + props.padding.bottom);
  if (props.title) {
    height = static_cast<int16_t>(height + target.lineHeight(props.titleText.font) + props.gap);
  }
  if (props.headline) {
    height = static_cast<int16_t>(height + measureWrappedText(target, props.headline, props.headlineText, contentW).height +
                                  props.gap);
  }
  if (props.message) {
    height = static_cast<int16_t>(height + measureWrappedText(target, props.message, props.messageText, contentW).height);
  }
  if (props.options && props.optionCount > 0) {
    const uint8_t shown = optionDialogShownCount(props);
    const int16_t buttonsH = props.verticalOptions
                                 ? static_cast<int16_t>(shown * props.buttonHeight + (shown - 1) * props.gap)
                                 : props.buttonHeight;
    height = static_cast<int16_t>(height + props.gap + buttonsH);
  }
  return height;
}

template <size_t MaxInteractions>
void optionDialog(Frame<MaxInteractions>& frame, Rect rect, const OptionDialogProps& props) {
  if (props.dimBackground) {
    frame.target().fill(frame.screen(), Paint::dither(Color::LightGray));
  }
  StyleSet styles = props.styles.unset() ? defaultPopupStyles() : props.styles;
  const BoxStyle& style = styles.resolve(StateNormal);
  frame.target().fill(rect, style.background, style.radius, style.corners);
  if (style.border.kind != PaintKind::None && style.borderWidth > 0) {
    frame.target().stroke(rect, style.border, style.borderWidth, style.radius, style.corners);
  }

  Rect content = rect.inset(props.padding);
  int16_t cursorY = content.y;
  if (props.title) {
    const int16_t lh = frame.target().lineHeight(props.titleText.font);
    drawText(frame.target(), Rect{content.x, cursorY, content.width, lh}, props.title, props.titleText);
    cursorY = static_cast<int16_t>(cursorY + lh + props.gap);
  }

  if (props.headline) {
    // Wrap and draw in one layoutText pass so the reserved height always
    // matches the rendered lines; the height-1 rect top-anchors the block at
    // the cursor (vertical centering only engages when the rect is taller
    // than the text).
    const int16_t lh = frame.target().lineHeight(props.headlineText.font);
    TextStyle lineStyle = props.headlineText;
    lineStyle.align = TextAlign::Left;  // runs arrive already positioned
    lineStyle.maxLines = 1;
    int16_t lines = 0;
    layoutText(frame.target(), Rect{content.x, cursorY, content.width, 1}, props.headline, props.headlineText,
               [&](const char* line, Rect r) {
                 frame.target().text(r, line, lineStyle);
                 ++lines;
               });
    cursorY = static_cast<int16_t>(cursorY + lines * lh + props.gap);
  }

  const uint8_t shown = optionDialogShownCount(props);
  const uint8_t first = optionDialogFirstShown(props);
  int16_t buttonsH = 0;
  if (props.options && props.optionCount > 0) {
    buttonsH = props.verticalOptions ? static_cast<int16_t>(shown * props.buttonHeight + (shown - 1) * props.gap)
                                     : props.buttonHeight;
  }

  if (props.message) {
    Rect messageRect{content.x, cursorY, content.width,
                     static_cast<int16_t>(content.bottom() - buttonsH - (buttonsH ? props.gap : 0) - cursorY)};
    drawText(frame.target(), messageRect, props.message, props.messageText);
  }

  if (!props.options || props.optionCount == 0) return;
  Rect buttons{content.x, static_cast<int16_t>(content.bottom() - buttonsH), content.width, buttonsH};
  if (shown < props.optionCount) {
    // Scroll bar right of the options: a light track and a solid thumb sized
    // to the shown share.
    constexpr int16_t BAR_W = 4;
    buttons.width = static_cast<int16_t>(buttons.width - BAR_W - props.gap);
    const Rect track{static_cast<int16_t>(buttons.right() + props.gap), buttons.y, BAR_W, buttons.height};
    frame.target().fill(track, Paint::dither(Color::LightGray));
    const int16_t thumbH = static_cast<int16_t>(track.height * shown / props.optionCount);
    const int16_t thumbY = static_cast<int16_t>(track.y + track.height * first / props.optionCount);
    frame.target().fill(Rect{track.x, thumbY, BAR_W, thumbH}, Paint::solid(Color::Black));
  }
  for (uint8_t i = first; i < first + shown; ++i) {
    const DialogOption& option = props.options[i];
    Rect optionRect;
    if (props.verticalOptions) {
      optionRect = Rect{buttons.x, static_cast<int16_t>(buttons.y + (i - first) * (props.buttonHeight + props.gap)),
                        buttons.width, props.buttonHeight};
    } else {
      const int16_t w =
          static_cast<int16_t>((buttons.width - (props.optionCount - 1) * props.gap) / props.optionCount);
      optionRect = Rect{static_cast<int16_t>(buttons.x + i * (w + props.gap)), buttons.y, w, buttons.height};
    }
    ButtonProps bp;
    bp.label = option.label;
    bp.action = option.action;
    bp.value = option.value;
    bp.inputMask = props.inputMask;
    bp.state = option.state;
    bp.text = props.buttonText;
    bp.styles = props.buttonStyles;
    bp.minTouchSize = frame.device().minTouchSize;
    bp.enabled = option.enabled;
    button(frame, optionRect, bp);
  }
}

}  // namespace ui
}  // namespace freeink
