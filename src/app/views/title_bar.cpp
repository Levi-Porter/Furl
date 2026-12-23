#include "app/views/title_bar.hpp"

#include "app/gfx/roll.hpp"
#include "app/views/update_sheet.hpp"

namespace furl::app {

void CaptionButton::paint(Canvas& c) {
    const float hover = c.follow(hover_), press = c.follow(press_);
    const Rect r = rect();
    Color ink = c[ui()->active() ? Tok::text1 : Tok::text3];
    if (part_ == CaptionPart::close) {
        const Color red = c[Tok::close_hover];
        c.fill(r, red.alpha(hover).mix(red.mix(c[Tok::bg], 0.25f), press));
        ink = ink.mix(c[Tok::on_danger], std::max(hover, press));
    } else {
        const Color base = c.theme().dark ? c[Tok::surface2] : c[Tok::surface3];
        c.fill(r, base.alpha(hover).mix(c[Tok::surface3], press));
    }
    Icon icon = Icon::close;
    if (part_ == CaptionPart::minimize) icon = Icon::minimize;
    if (part_ == CaptionPart::maximize)
        icon = static_cast<const TitleBar*>(parent())->maximized() ? Icon::restore : Icon::maximize;
    c.icon(r, icon, ink, 10);
}

TitleBar::TitleBar(App& app) : app_(app) {
    back_ = add<Button>(L"", Icon::back, Button::Look::ghost);
    back_->set_label(L"Back"), back_->set_tooltip(L"Back  (Esc)"), back_->tagged("back");
    back_->on_click = [this] { app_.go_back(); };
    update_ = add<Button>(L"Update", Icon::none, Button::Look::accent);
    update_->tagged("update");
    update_->on_click = [this] { app_.show_update(); };
    update_->show(false);
    settings_ = add<Button>(L"", Icon::settings, Button::Look::ghost);
    settings_->set_label(L"Settings"), settings_->set_tooltip(L"Settings  (Ctrl+,)"),
        settings_->tagged("settings");
    settings_->on_click = [this] { app_.show_settings(); };
    minimize_ = add<CaptionButton>(CaptionPart::minimize, L"Minimise");
    maximize_ = add<CaptionButton>(CaptionPart::maximize, L"Maximise");
    close_ = add<CaptionButton>(CaptionPart::close, L"Close");
    minimize_->tagged("minimize"), maximize_->tagged("maximize"), close_->tagged("close");
    minimize_->on_click = [this] { app_.host.window_command(Host::Command::minimize); };
    maximize_->on_click = [this] { app_.host.window_command(Host::Command::maximize_or_restore); };
    close_->on_click = [this] { app_.host.window_command(Host::Command::close); };
    back_->show(false);
}

void TitleBar::refresh() {
    const auto* view = app_.view();
    title_ = view ? view->title() : L"Furl";
    back_->show(view && view->has_back());
    const auto name = view ? view->window_title() : title_;
    app_.host.set_title(name == L"Furl" ? name : name + L" - Furl");
    relayout();
}

void TitleBar::updates_changed() {
    update_->show(app_.update_offered());
    if (update_->visible()) update_->set_tooltip(available_text(app_.update_status().latest));
}

void TitleBar::set_maximized(bool on) {
    if (maximized_ != on) maximized_ = on, repaint();
}

void TitleBar::layout() {
    Rect r = rect();
    close_->place(r.cut_right(46));
    maximize_->place(r.cut_right(46));
    minimize_->place(r.cut_right(46));
    settings_->place(r.cut_right(40, 8).middle(32, 32));
    if (update_->visible()) {
        const float w = update_->measure(0).w;
        update_->place(r.cut_right(w, 12).middle(w, 28));
    }
    r.cut_left(back_->visible() ? 8.f : 16.f);
    if (back_->visible()) back_->place(r.cut_left(32, 10).middle(32, 32));
    icon_ = r.cut_left(24, 8);
    text_ = r;
}

CaptionPart TitleBar::part_at(Point p) const {
    if (!rect().contains(p)) return CaptionPart::none;
    for (const auto* b : {minimize_, maximize_, close_})
        if (b->rect().contains(p)) return b->part();
    for (const auto* b : {back_, update_, settings_})
        if (b->visible() && b->rect().contains(p)) return CaptionPart::none;
    return icon_.contains(p) ? CaptionPart::icon : CaptionPart::caption;
}

void TitleBar::paint(Canvas& c) {
    Roll::fitted(20, c.scale()).draw_still(c, icon_, brand_bands(c.theme()));
    c.text(text_, c.text_engine().fit_middle(title_, Type::row, text_.w), {.type = Type::row},
           c[ui()->active() ? Tok::text1 : Tok::text3]);
    paint_children(c);
}

void TitleBar::paint_caption(Canvas& c) {
    for (auto* b : {minimize_, maximize_, close_}) b->paint(c);
}

Widget* TitleBar::caption_hit(Point p) {
    for (auto* b : {minimize_, maximize_, close_})
        if (b->rect().contains(p)) return b;
    return nullptr;
}

}  // namespace furl::app
