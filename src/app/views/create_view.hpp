// New archive: what goes in on the left, how to pack it on the right.
#pragma once

#include "app/core/app.hpp"
#include "app/ui/list.hpp"
#include "app/ui/scroll.hpp"
#include "app/ui/text_field.hpp"

namespace furl::app {

class InputList : public ListBase {
  public:
    explicit InputList(App& app);
    std::function<void(std::size_t)> on_remove;

    [[nodiscard]] std::size_t count() const override;
    void paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) override;
    [[nodiscard]] std::wstring row_label(std::size_t row) const override;
    void row_menu(std::size_t row, Point at) override;
    bool mouse_down(const MouseEvent& e) override;
    void mouse_move(const MouseEvent& e) override;
    void mouse_leave() override;
    bool key_down(const KeyEvent& e) override;
    [[nodiscard]] std::wstring label() const override { return L"Files to put into the archive"; }

  private:
    [[nodiscard]] Rect remove_rect(const Rect& row) const;
    App& app_;
    bool on_cross_ = false;
};

// Fast, Balanced, Maximum as three cards; arrow keys move between them.
class LevelCards : public Control {
  public:
    void select(Level level) { level_ = level, repaint(); }
    void set_format(Format format) {
        format_ = format, repaint();
    }  // the levels of each are worth something else
    [[nodiscard]] Level selected() const { return level_; }
    std::function<void(Level)> on_change;

    [[nodiscard]] Size measure(float max_width) override { return {max_width, 3 * kCard + 2 * kGap}; }
    void paint(Canvas& c) override;
    void mouse_move(const MouseEvent& e) override;
    void mouse_leave() override;
    void mouse_up(const MouseEvent& e) override;
    bool key_down(const KeyEvent& e) override;
    [[nodiscard]] Role role() const override { return Role::radio; }
    [[nodiscard]] std::wstring label() const override { return L"Level"; }
    [[nodiscard]] std::wstring value() const override;
    [[nodiscard]] std::pair<std::size_t, std::size_t> items() const override { return {0, 3}; }
    [[nodiscard]] Item item(std::size_t i) const override;
    void select_item(std::size_t i) override { pick(static_cast<int>(i)); }
    void invoke_item(std::size_t i) override { pick(static_cast<int>(i)); }

  private:
    static constexpr float kCard = 54, kGap = 6;
    [[nodiscard]] Rect card(int index) const;
    [[nodiscard]] int index_at(Point p) const;
    void pick(int index);
    Level level_ = Level::balanced;
    Format format_ = Format::furl;
    int hot_ = -1;
};

// How hard a password is to guess, 0 to 4.
[[nodiscard]] int password_strength(std::wstring_view password);

class StrengthBar : public Widget {
  public:
    void set(std::wstring_view password, bool mismatch, bool hides_names);
    [[nodiscard]] Size measure(float max_width) override { return {max_width, 40}; }
    void paint(Canvas& c) override;
    [[nodiscard]] Role role() const override { return Role::text; }
    [[nodiscard]] std::wstring label() const override;

  private:
    int strength_ = 0;
    bool empty_ = true, mismatch_ = false, hides_names_ = true;
};

class CreateForm : public Widget {
  public:
    explicit CreateForm(App& app);
    [[nodiscard]] Size measure(float max_width) override;
    void layout() override;
    void paint(Canvas& c) override;
    void load();  // from the draft
    void suggest_name();
    bool check();  // false when something is missing; points at it
    [[nodiscard]] fs::path target() const;

    TextField* name;
    Button* format;  // at the end of the name, showing the extension
    TextField* folder;
    Button* browse;
    LevelCards* levels;
    Switch* protect;
    TextField* password;
    TextField* repeated;
    StrengthBar* strength;

  private:
    void passwords_changed();
    void open_formats();
    void choose(Format chosen);
    void format_changed(bool animate = true);
    App& app_;
    Rect name_label_, folder_label_, level_label_;
    bool folder_typed_ = false;
};

class CreateView : public View {
  public:
    explicit CreateView(App& app);
    ~CreateView() override;
    void add_paths(std::vector<fs::path> paths);
    void add_ready(fs::path path, bool folder, ScanTotals totals);  // already counted: screenshots and tests

    [[nodiscard]] std::wstring window_title() const override { return L"New archive"; }
    [[nodiscard]] std::wstring label() const override { return L"New archive"; }
    void shown() override;
    void back() override;
    bool shortcut(const KeyEvent& e) override;
    [[nodiscard]] bool takes_drop() const override { return true; }
    void drag(const DragFiles* files) override;
    void drop(std::vector<fs::path> paths) override { add_paths(std::move(paths)); }
    void layout() override;
    void paint(Canvas& c) override;
    void create();  // asks what is unclear, then starts

  private:
    void items_changed();
    void scan_items(std::vector<unsigned> ids);
    void begin(const fs::path& archive);

    InputList* list_;
    Button* add_files_;
    Button* add_folder_;
    CompositionBar* bar_;
    ScrollView* scroll_;
    CreateForm* form_;
    Button* create_;
    Rect card_, total_, heading_;
    ScanTotals sum_;
    bool counting_ = false;
    Fade drag_;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);  // for messages from scans that outlive the view
    std::vector<std::jthread> scans_;
};

}  // namespace furl::app
