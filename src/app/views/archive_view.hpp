// Inside an archive: what it is at the top, what can be done with it, where we are, and the files.
#pragma once

#include "app/core/app.hpp"
#include "app/core/worker.hpp"
#include "app/ui/menu.hpp"
#include "app/ui/text_field.hpp"
#include "app/views/archive_list.hpp"

namespace furl::app {

// The path being browsed as a row of links.
class Breadcrumb : public Widget {
  public:
    std::function<void(std::wstring)> on_go;  // full path of the folder, "" for the top
    void set(std::wstring archive, std::wstring_view folder);
    void layout() override;
    void paint(Canvas& c) override;

  private:
    struct Part {
        std::wstring name, path;
        Button* button = nullptr;
    };
    std::vector<Part> parts_;
    Button* more_ = nullptr;  // stands for the parts that do not fit
    std::size_t hidden_ = 0;
};

class ArchiveView : public View {
  public:
    explicit ArchiveView(App& app);
    ~ArchiveView() override;

    [[nodiscard]] std::wstring title() const override;
    [[nodiscard]] std::wstring label() const override { return title(); }
    [[nodiscard]] std::wstring value() const override { return facts_text_; }
    void shown() override;
    void back() override;
    void forward() override;
    bool shortcut(const KeyEvent& e) override;
    [[nodiscard]] bool takes_drop() const override;
    void refuse_drop() override;
    void drag(const DragFiles* files) override;
    void drag_move(Point p) override;
    void drop(std::vector<fs::path> paths) override;

    [[nodiscard]] bool shows(const std::shared_ptr<Session>& s) const { return session_ == s; }
    void model_ready();     // the session has its model now
    void model_detached();  // same contents, but the file is about to be replaced
    void browse(std::wstring folder, bool remember = true);
    void search(const std::wstring& text);
    [[nodiscard]] ArchiveList& list() const { return *list_; }
    [[nodiscard]] TextField& search_field() const { return *search_; }
    [[nodiscard]] bool working() const { return worker_.busy(); }

    void layout() override;
    void paint(Canvas& c) override;

  private:
    struct Choice {
        std::vector<std::uint32_t> entries;  // empty = everything
        std::wstring prefix, what;
    };
    [[nodiscard]] Choice choice() const;
    void refresh(bool keep_scroll);
    void rows_ready(std::vector<NodeId> rows, bool searching, Query query, bool keep_scroll);
    void step_history(bool forward);
    void go_up();
    void selection_changed();
    void open_node(NodeId id);
    void extract_menu(Point at, bool under_button);
    [[nodiscard]] std::vector<MenuItem> extract_items() const;
    void row_menu(NodeId id, Point at);
    void delete_selection();
    [[nodiscard]] bool ready() const;  // the contents on screen are those of the file
    [[nodiscard]] bool can_change() const;
    [[nodiscard]] std::wstring only_read() const;  // why nothing can be added or deleted
    void say_only_read();
    void show_info();
    void sort_by(Column column);
    void say_drop();

    [[nodiscard]] Session& session() const { return *session_; }

    std::shared_ptr<Session> session_;  // its own hold: the view still fades out after the app let go

    Button* extract_;
    Button* add_;
    Button* delete_;
    Button* test_;
    Button* info_;
    TextField* search_;
    Button* up_;
    Breadcrumb* crumbs_;
    ArchiveList* list_;
    CompositionBar* bar_;
    LatestWorker worker_;
    Rect roll_, name_, facts_, status_, results_, message_;
    std::wstring facts_text_, status_text_, selection_text_, drag_text_;
    std::vector<Band> bands_;
    bool bands_dark_ = false;
    std::wstring held_;                        // what is being dragged over the window
    std::optional<std::wstring> drop_folder_;  // the folder under it, if any
    Fade turn_, drag_, wait_;
    double loading_since_ = 0;
    bool searching_ = false;
};

}  // namespace furl::app
