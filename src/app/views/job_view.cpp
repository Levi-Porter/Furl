#include "app/views/job_view.hpp"

#include <format>

#include "app/base/format.hpp"
#include "app/gfx/roll.hpp"

namespace furl::app {
namespace {
constexpr float kColumn = 560, kRoll = 220, kRipple = 3.2f;
constexpr double kGraphSeconds = 30;
}  // namespace

// ---------------------------------------------------------------------------------------------
// Skipped files
// ---------------------------------------------------------------------------------------------

void SkippedList::set(std::vector<Skipped> items) {
    items_ = std::move(items);
    reasons_.clear();
    names_ = 0;
    for (const auto& s : items_) {
        reasons_.push_back(s.reason.detail.empty() ? describe(s.reason) : s.reason.detail);
        // Measuring a few hundred is plenty; longer names are cut in the middle anyway.
        if (reasons_.size() < 300)
            names_ =
                std::max(names_, ui()->text().measure(s.path.filename().wstring(), {.type = Type::row}).w);
    }
    rows_changed(false);
}

std::wstring SkippedList::row_label(std::size_t row) const {
    return items_[row].path.filename().wstring() + L". " + reasons_[row];
}

void SkippedList::paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) {
    const Rect box = r.inset(4, 1);
    if (look.hot || look.selected) c.fill(box, c[look.selected ? Tok::surface3 : Tok::surface2], 6);
    if (look.ring) c.stroke(box, c[Tok::focus], 6, 2);
    Rect line = r.inset(14, 0);
    const auto name = items_[row].path.filename().wstring();
    const Rect left = line.cut_left(std::min(line.w * 0.36f, names_ + 4), 20);
    c.text(left, c.text_engine().fit_middle(name, Type::row, left.w), {.type = Type::row}, c[Tok::text1]);
    c.text(line, reasons_[row], {.type = Type::row}, c[Tok::text2]);
}

// ---------------------------------------------------------------------------------------------
// Job
// ---------------------------------------------------------------------------------------------

JobView::JobView(App& app, const JobPlan& plan)
    : View(app),
      kind_(plan.kind),
      subject_(plan.subject),
      archive_(plan.archive),
      destination_(plan.destination),
      stripes_(plan.stripes) {
    if (plan.source) checksums_ = plan.source->info().has_checksums;
    switch (kind_) {
        case JobKind::create:
            verb_ = L"Furling", spoken_ = L"Creating";
            break;
        case JobKind::extract:
            verb_ = L"Unfurling", spoken_ = L"Extracting";
            break;
        case JobKind::test:
            verb_ = L"Testing";
            break;
        case JobKind::add:
            verb_ = L"Adding to";
            break;
        case JobKind::remove:
            verb_ = L"Deleting from";
            break;
    }
    if (spoken_.empty()) spoken_ = verb_;
    cancel_ = add<Button>(L"Cancel");
    cancel_->tagged("cancel");
    cancel_->on_click = [this] { cancelling(); };
    skipped_ = add<SkippedList>();
    skipped_->show(false);
    headline_ = L"0%";
    facts_ = {{{L"-", L"speed"},
               {L"0:00", L"elapsed"},
               {L"-", L"left"},
               {L"-", kind_ == JobKind::test      ? L"checked"
                      : kind_ == JobKind::extract ? L"unpacked"
                                                  : L"packed"}}};
}

std::wstring JobView::title() const {
    return kind_ == JobKind::extract ? L"Furl" : archive_.filename().wstring();
}

void JobView::cancelling() {
    if (state_ != State::running || cancelling_) return;
    cancelling_ = true;
    cancel_->set_text(L"Cancelling...");
    cancel_->enable(false);
    if (app_.job()) app_.job()->cancel();
}

void JobView::back() {
    if (state_ == State::running) {
        // A stray Escape should not cost minutes of work.
        if (news_.seconds > 5) {
            app_.ask_to_stop();
        } else {
            cancelling();
        }
    } else {
        leave();
    }
}

void JobView::leave() {
    app_.host.taskbar(TaskbarState::none, 0);
    if (app_.one_task) {
        app_.host.close_window();
    } else if (kind_ == JobKind::create && state_ == State::failed) {
        app_.show_create();  // everything typed is still there
    } else if (kind_ != JobKind::create && app_.session) {
        app_.show_archive();
    } else {
        app_.draft.reset();
        app_.show_home();
    }
}

void JobView::news(const JobNews& n) {
    if (state_ != State::running) return;
    news_ = n;
    const double fraction =
        n.bytes_total ? static_cast<double>(n.bytes_done) / static_cast<double>(n.bytes_total) : 0;
    roll_.to(std::clamp(fraction, 0.0, 1.0));
    if (auto percent = std::format(L"{}%", static_cast<int>(fraction * 100)); percent != headline_) {
        headline_ = std::move(percent);
        app_.host.set_title(
            std::format(L"{} {} - Furl", headline_, subject_));  // for the taskbar and Alt+Tab
    }

    // Speed over the last tenth of a second or more, smoothed; single callbacks are far too jumpy.
    if (const double span = n.seconds - last_seconds_; span >= 0.1 || (last_seconds_ == 0 && span > 0.02)) {
        const double now_speed =
            static_cast<double>(n.bytes_done - std::min(n.bytes_done, last_bytes_)) / span;
        speed_ = samples_.empty() ? now_speed : speed_ + (now_speed - speed_) * std::min(1.0, span * 3.5);
        samples_.push_back({n.seconds, speed_});
        while (samples_.size() > 2 && samples_[1].at < n.seconds - kGraphSeconds) samples_.pop_front();
        last_seconds_ = n.seconds, last_bytes_ = n.bytes_done;
        double highest = 1;
        for (const auto& s : samples_) highest = std::max(highest, s.speed);
        if (peak_.target() <= 0) peak_.snap(highest * 1.2);
        peak_.to(highest * 1.2);
    }
    facts_[0].value = speed_ > 0 ? format_speed(speed_) : L"-";
    facts_[1].value = format_clock(n.seconds);
    // The rest at the average speed so far, which wanders less than the current one.
    const double average =
        n.seconds > 0.4 && n.bytes_done ? static_cast<double>(n.bytes_done) / n.seconds : 0;
    facts_[2].value =
        average > 0 && n.bytes_total
            ? format_clock(std::ceil(
                  static_cast<double>(n.bytes_total - std::min(n.bytes_total, n.bytes_done)) / average))
            : L"-";
    if (kind_ == JobKind::test) {
        facts_[3].value =
            std::format(L"{} of {}", format_size_round(n.bytes_done), format_size_round(n.bytes_total));
    } else if (kind_ == JobKind::extract) {
        facts_[3].value =
            std::format(L"{} to {}", format_size_round(n.bytes_packed), format_size_round(n.bytes_done));
    } else {
        facts_[3].value =
            std::format(L"{} to {}", format_size_round(n.bytes_done), format_size_round(n.bytes_packed));
    }
    repaint();
}

void JobView::done(const Result<Stats>& result) {
    const float at = static_cast<float>(roll_.value());
    cancel_->show(false);
    facts_out_.go(1, now(), Motion::kHover);
    const auto button = [this](std::wstring text, const char* tag, bool main, std::function<void()> action) {
        auto* b = add<Button>(std::move(text), Icon::none, main ? Button::Look::accent : Button::Look::plain);
        b->tagged(tag);
        b->on_click = std::move(action);
        return b;
    };
    const auto folder =
        destination_.filename().empty() ? destination_.wstring() : destination_.filename().wstring();
    if (!result) {
        state_ = State::failed;
        const auto& error = result.error();
        headline_ = kind_ == JobKind::create      ? L"The archive was not created"
                    : kind_ == JobKind::extract   ? L"Not everything was extracted"
                    : kind_ != JobKind::test      ? L"The archive was not changed"
                    : error.code == Errc::corrupt ? L"This archive is damaged"
                                                  : L"This archive could not be tested";
        spoken_ = headline_;
        summary_ = describe(error);
        roll_.snap(static_cast<double>(at));
        const auto back = kind_ == JobKind::create ? L"Change and try again" : L"Back";
        if (kind_ == JobKind::extract && error.code == Errc::corrupt) {
            // The engine has written all that it could read before it gave up on the rest.
            summary_ += std::format(L"\nWhat could be read is in {}, but something may be missing.", folder);
            first_ = button(L"Show in folder", "show", true, [this] { app_.host.reveal(destination_); });
            second_ = button(back, "done", false, [this] { leave(); });
        } else {
            first_ = button(back, "done", true, [this] { leave(); });
        }
        details_ = add<Details>(error_details(error));
        details_->tagged("details");
        details_->set_centred(true);
        ui()->focus(first_, false);
        relayout();
        return;
    }

    state_ = State::finished;
    const auto& s = *result;
    // Let the roll finish its last stretch while the result is already there to read.
    finish_from_ = at;
    finish_.snap(0);
    finish_.go(1, now(), 0.4);
    if (kind_ == JobKind::extract) flat_.snap(0), flat_.go(1, now(), 0.55, Ease::in_out);

    if (kind_ == JobKind::test) {
        // Without checksums a file with wrong bytes in it reads as well as any other. Do not promise more.
        headline_ = checksums_ ? L"No problems found" : L"Everything could be read";
        summary_ = std::format(L"{} {} in {}", plural(s.files, L"file", L"files"),
                               checksums_ ? L"checked" : L"read", format_seconds(s.seconds));
        spoken_ = headline_;
        if (!checksums_)
            summary_ += L".\nThis archive has no checksums, so damage inside a file would not show.";
        first_ = button(L"Done", "done", true, [this] { leave(); });
    } else if (kind_ == JobKind::extract) {
        headline_ = std::format(L"Unfurled in {}", format_seconds(s.seconds));
        spoken_ = std::format(L"Done in {}", format_seconds(s.seconds));
        summary_ = std::format(L"{}, {}, extracted to {}", plural(s.files, L"file", L"files"),
                               format_size_round(s.bytes_in), folder);
        first_ = button(L"Show in folder", "show", true, [this] { app_.host.reveal(destination_); });
        second_ = button(L"Done", "done", false, [this] { leave(); });
    } else {
        headline_ = std::format(L"Furled in {}", format_seconds(s.seconds));
        spoken_ = std::format(L"Archive created in {}", format_seconds(s.seconds));
        summary_ =
            std::format(L"{} became {}", format_size_round(s.bytes_in), format_size_round(s.bytes_packed));
        if (const auto saved = saved_text(s.bytes_in, s.bytes_packed); !saved.empty())
            summary_ += L", " + saved;
        first_ = button(L"Open archive", "open", true, [this] {
            app_.draft.reset();
            app_.one_task = false;
            app_.open_archive(archive_);
        });
        second_ = button(L"Show in folder", "show", false, [this] { app_.host.reveal(archive_); });
        third_ = button(L"Done", "done", false, [this] { leave(); });
    }
    skipped_count_ = s.skipped.size();
    if (skipped_count_) skipped_->set(s.skipped), skipped_->show(true);
    ui()->focus(first_, false);
    relayout();
}

void JobView::settle() {
    roll_.snap(roll_.target());
    peak_.snap(peak_.target());
}

void JobView::layout() {
    Rect r = rect();
    const bool list = skipped_count_ > 0;
    // Everything under the roll has a fixed height; the roll takes what is left, up to its full size.
    constexpr float below = 10 + 66 + 24 + 14 + 56 + 14 + 40 + 10 + 22 + 14 + 32;
    const float roll = std::clamp(r.h - below - 40, 96.f, kRoll);
    const float spare = std::max(0.f, r.h - below - roll);
    r.cut_top(spare * 0.42f);
    stage_ = r.cut_top(roll, 10);
    const Rect column = r.middle(std::min(kColumn, r.w - 48), r.h);
    Rect col = column;
    percent_ = col.cut_top(66);
    if (state_ == State::running) {
        subject_rect_ = col.cut_top(24, 14);
        graph_ = col.cut_top(56, 14);
        facts_rect_ = col.cut_top(40, 10);
        file_ = col.cut_top(22, 14);
        const float w = std::max(104.f, cancel_->measure(0).w);
        cancel_->place(col.cut_top(32).middle(w, 32));
        return;
    }
    percent_.h = 42;
    col = column;
    col.cut_top(42);
    const auto summary =
        ui()->text().measure(summary_, {.type = Type::body, .align = Align::centre, .wrap = true}, col.w);
    summary_rect_ = col.cut_top(std::max(24.f, summary.h + 4), 18);
    float width = -8;
    std::vector<Button*> buttons;
    for (auto* b : {first_, second_, third_})
        if (b) buttons.push_back(b), width += std::max(104.f, b->measure(0).w) + 8;
    Rect row = col.cut_top(32, 20).middle(width, 32);
    for (auto* b : buttons) b->place(row.cut_left(std::max(104.f, b->measure(0).w), 8));
    if (details_) {
        const float w = std::min(col.w, 460.f), h = details_->measure(w).h;
        details_->place(col.cut_top(h).middle(w, h));
    }
    if (list) {
        Rect box = Rect{rect().x + 24, col.y, rect().w - 48, rect().bottom() - 20 - col.y};
        if (box.w > 760) box = box.middle(760, box.h);
        const float rows =
            std::min(static_cast<float>(skipped_count_), std::max(1.f, std::floor((box.h - 44) / 32)));
        skipped_card_ = {box.x, box.y, box.w, 40 + rows * 32 + 6};
        Rect inner = skipped_card_;
        skipped_title_ = inner.cut_top(40).inset(14, 0);
        skipped_->place({inner.x, inner.y, inner.w, rows * 32});
    }
}

void JobView::paint_stage(Canvas& c) {
    if (state_ == State::running && roll_.step(c.now(), 0.0004)) c.request_frame();
    const float last = c.follow(finish_), flat = c.follow(flat_);
    float progress = static_cast<float>(roll_.value());
    if (state_ == State::finished) progress = finish_from_ + (1 - finish_from_) * last;

    const Roll roll(stage_.h / 2, 6.5f, 1.1f, 0.19f);
    const float x = stage_.centre().x, ground = stage_.bottom() - roll.thickness() / 2;
    auto bands = bands_of(c.theme(), stripes_);
    if (stripes_.empty()) bands = {{c.theme().roll_coral, 1}};
    if (state_ == State::failed) {
        for (auto& b : bands)
            b.color = b.color.mix(c[Tok::text3], 0.72f).over(c[Tok::bg]).mix(c[Tok::bg], 0.35f);
    }

    if (kind_ == JobKind::test) {
        // Nothing is wound or unwound; what has been read lights up along the ribbon.
        std::vector<Band> lit;
        float at = 0;
        const auto dim = [&](const Color& color) { return color.mix(c[Tok::surface3], 0.80f); };
        for (const auto& b : bands) {
            const float to = at + b.share, cut = std::clamp(progress, at, to);
            if (cut > at) lit.push_back({b.color, cut - at});
            if (to > cut) lit.push_back({dim(b.color), to - cut});
            at = to;
        }
        roll.draw(c, {x, ground}, roll.rest(), lit);
        return;
    }
    if (kind_ != JobKind::extract) {
        roll.draw(c, {x, ground}, roll.start() + (roll.rest() - roll.start()) * progress, bands,
                  rect().right() + 20, kRipple);
        return;
    }
    const float wound = roll.rest() + (roll.start() - roll.rest()) * progress;
    if (flat <= 0) {
        roll.draw(c, {x, ground}, wound, bands, rect().right() + 20, kRipple);
        return;
    }
    // All laid out: the last curl opens and the whole ribbon comes to rest in the middle, every stripe on
    // show.
    const float width = std::min(rect().w - 96, 620.f);
    roll.draw_unfurl(c, flat, {x, ground}, {x - width / 2, stage_.centre().y + 14, width, 0}, bands,
                     rect().right() + 20, kRipple);
}

void JobView::paint_graph(Canvas& c) {
    if (peak_.step(c.now(), peak_.target() * 0.002)) c.request_frame();
    c.hline(graph_.x, graph_.right(), graph_.bottom() - 1, c[Tok::line_strong]);
    if (samples_.size() < 2) return;
    // Short jobs fill the whole width; after half a minute the graph starts to scroll.
    const double end = samples_.back().at, range = std::clamp(end - samples_.front().at, 0.3, kGraphSeconds),
                 top = std::max(1.0, peak_.value());
    const auto at = [&](const Sample& s) {
        const double x = 1 - (end - s.at) / range;
        return D2D1_POINT_2F{
            graph_.x + static_cast<float>(x) * graph_.w,
            graph_.bottom() - 1 - static_cast<float>(std::min(1.0, s.speed / top)) * (graph_.h - 4)};
    };
    const auto clip = c.clip({graph_.x, graph_.y - 2, graph_.w, graph_.h + 2});
    for (const bool area : {true, false}) {
        ComPtr<ID2D1PathGeometry1> shape;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(c.gfx().factory()->CreatePathGeometry(&shape)) || FAILED(shape->Open(&sink))) return;
        const auto n = samples_.size();
        const auto point = [&](std::size_t i) { return at(samples_[std::min(i, n - 1)]); };
        if (area) {
            sink->BeginFigure({point(0).x, graph_.bottom() - 1}, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(point(0));
        } else {
            sink->BeginFigure(point(0), D2D1_FIGURE_BEGIN_HOLLOW);
        }
        for (std::size_t i = 0; i + 1 < n; ++i) {
            // Catmull-Rom: the slope at each sample follows its neighbours.
            const auto before = point(i ? i - 1 : 0), from = point(i), to = point(i + 1),
                       after = point(i + 2);
            const float floor_y = graph_.bottom() - 1;
            sink->AddBezier(D2D1::BezierSegment(
                {from.x + (to.x - before.x) / 6, std::min(floor_y, from.y + (to.y - before.y) / 6)},
                {to.x - (after.x - from.x) / 6, std::min(floor_y, to.y - (after.y - from.y) / 6)}, to));
        }
        if (area) sink->AddLine({point(n - 1).x, graph_.bottom() - 1});
        sink->EndFigure(area ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        sink->Close();
        if (area) {
            c.path(shape.Get(), c[Tok::accent].alpha(c.theme().dark ? 0.20f : 0.14f));
        } else {
            c.path_stroke(shape.Get(), c[Tok::accent], 1.75f, true, true);
        }
    }
}

void JobView::paint(Canvas& c) {
    paint_stage(c);
    if (state_ == State::running) {
        c.text(percent_, headline_, {.type = Type::huge, .align = Align::centre, .tabular = true},
               c[Tok::text1]);
        c.text(subject_rect_, std::format(L"{} {}", verb_, subject_),
               {.type = Type::body, .align = Align::centre}, c[Tok::text2]);
        paint_graph(c);
        Rect row = facts_rect_;
        const float w = row.w / 4;
        for (const auto& f : facts_) {
            Rect cell = row.cut_left(w);
            c.text(cell.cut_top(21), f.value,
                   {.type = Type::body_strong, .align = Align::centre, .tabular = true}, c[Tok::text1]);
            c.text(cell, f.label, {.type = Type::caption, .align = Align::centre}, c[Tok::text2]);
        }
        const auto file = news_.phase == Phase::scanning ? std::wstring(L"Looking at the files...")
                          : news_.phase == Phase::finishing
                              ? std::wstring(L"Finishing...")
                              : c.text_engine().fit_middle(news_.current, Type::caption, file_.w);
        c.text(file_, file, {.type = Type::caption, .align = Align::centre}, c[Tok::text2]);
    } else {
        const float in = c.follow(facts_out_);
        const auto fade = c.layer(in, rect());
        c.text(percent_, headline_, {.type = Type::title, .align = Align::centre, .tabular = true},
               c[Tok::text1]);
        c.text(summary_rect_, summary_,
               {.type = Type::body, .align = Align::centre, .wrap = true, .tabular = true}, c[Tok::text2]);
        if (skipped_count_) {
            c.fill(skipped_card_, c[Tok::surface1], 10);
            c.stroke(skipped_card_, c[Tok::line], 10);
            Rect line = skipped_title_;
            c.icon(line.cut_left(16, 10), Icon::warning, c[Tok::warn], 16);
            c.text(line,
                   skipped_count_ == 1 ? std::wstring(L"1 file was skipped")
                                       : std::format(L"{} files were skipped", format_count(skipped_count_)),
                   {.type = Type::row_strong}, c[Tok::text1]);
            c.hline(skipped_card_.x + 1, skipped_card_.right() - 1, skipped_card_.y + 39, c[Tok::line]);
        }
        paint_children(c);
        return;
    }
    paint_children(c);
}

}  // namespace furl::app
