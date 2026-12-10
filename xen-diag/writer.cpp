#include "writer.hpp"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cmath>

Writer::Writer(FILE *f) : f_(f) {}

Writer::~Writer() = default;

void Writer::Begin() {
    root_ = std::make_unique<Node>();
    root_->type = Type::Section;
    stack_.assign(1, root_.get());
}

void Writer::End() {
    while (stack_.size() > 1)
        Close();
    fputc('\n', f_);
    fflush(f_);
    stack_.clear();
    root_.reset();
}

void Writer::Open(const char *key, bool inlineObject, bool array) {
    Node *parent = stack_.back();
    auto node = std::make_unique<Node>();
    node->key = key ? key : "";
    if (array) {
        node->type = Type::List;
    } else if (parent->type == Type::List) {
        node->type = inlineObject ? Type::Row : Type::Section;
        node->block = !inlineObject;
    } else {
        node->type = Type::Section;
    }
    Node *raw = node.get();
    parent->children.push_back(std::move(node));
    stack_.push_back(raw);
}

void Writer::Object(const char *key) {
    Open(key, false, false);
}

void Writer::Inline(const char *key) {
    Open(key, true, false);
}

void Writer::Array(const char *key) {
    Open(key, false, true);
}

void Writer::Close() {
    if (stack_.size() <= 1)
        return;
    stack_.pop_back();
    if (stack_.size() == 1) {
        // A top-level section is complete: print it now, so it appears before later sections are gathered.
        Node &done = *root_->children.back();
        if (done.type == Type::List)
            RenderList(done, 0);
        else
            RenderSection(done, 0, true);
        fflush(f_);
        root_->children.pop_back();
    }
}

void Writer::Add(const char *key, const std::string &text) {
    Node *parent = stack_.back();
    if (parent == root_.get()) {
        fprintf(f_, "%s: %s\n", Label(key ? key : "").c_str(), text.c_str());
        return;
    }
    auto node = std::make_unique<Node>();
    node->type = Type::Value;
    node->key = key ? key : "";
    node->text = text;
    parent->children.push_back(std::move(node));
}

void Writer::Str(const char *key, const char *value) {
    Add(key, value ? value : "unknown");
}

void Writer::Str(const char *key, const std::string &value) {
    Add(key, value);
}

void Writer::U64(const char *key, uint64_t value) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%" PRIu64, value);
    Add(key, buf);
}

void Writer::I64(const char *key, int64_t value) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%" PRId64, value);
    Add(key, buf);
}

void Writer::Hex(const char *key, uint64_t value, int digits) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%0*" PRIX64, digits, value);
    Add(key, buf);
}

void Writer::Bool(const char *key, bool value) {
    Add(key, value ? "yes" : "no");
}

void Writer::Tri(const char *key, int value) {
    if (value < 0)
        Null(key);
    else
        Bool(key, value != 0);
}

void Writer::Dbl(const char *key, double value, int precision) {
    if (!std::isfinite(value)) {
        Null(key);
        return;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%.*f", precision, value);
    Add(key, buf);
}

void Writer::Null(const char *key) {
    Add(key, "unknown");
}

//
// Rendering
//

void Writer::Indent(size_t n) {
    for (size_t i = 0; i < n; i++)
        fputc(' ', f_);
}

std::string Writer::Label(const std::string &key) {
    std::string s = key;
    std::replace(s.begin(), s.end(), '_', ' ');
    return s;
}

bool Writer::IsScalarList(const Node &n) {
    if (n.type != Type::List)
        return false;
    for (const auto &c : n.children) {
        if (c->type != Type::Value)
            return false;
    }
    return true;
}

std::string Writer::Joined(const Node &n) {
    if (n.children.empty())
        return "(none)";
    std::string s;
    for (const auto &c : n.children) {
        if (!s.empty())
            s += ", ";
        s += c->text;
    }
    return s;
}

void Writer::RenderSection(const Node &n, size_t indent, bool topLevel) {
    std::string title = Label(n.key);
    if (topLevel) {
        std::transform(title.begin(), title.end(), title.begin(), [](unsigned char c) { return (char)toupper(c); });
        fprintf(f_, "\n%s\n", title.c_str());
        fprintf(f_, "%s\n", std::string(title.size(), '-').c_str());
        RenderBody(n, indent + 2);
    } else {
        Indent(indent);
        fprintf(f_, "%s\n", title.c_str());
        RenderBody(n, indent + 2);
    }
}

// Longer labels are not padded to: they push their own value right instead of every row's.
constexpr size_t MAX_LABEL_WIDTH = 40;

void Writer::RenderBody(const Node &n, size_t indent) {
    size_t width = 0;
    for (const auto &c : n.children) {
        if (c->type == Type::Value || IsScalarList(*c))
            width = std::max(width, Label(c->key).size());
    }
    width = std::min(width, MAX_LABEL_WIDTH);

    for (const auto &c : n.children) {
        if (c->type == Type::Value || IsScalarList(*c)) {
            std::string label = Label(c->key);
            Indent(indent);
            fputs(label.c_str(), f_);
            if (label.size() < width)
                Indent(width - label.size());
            std::string text;
            if (c->type == Type::Value)
                text = c->text;
            else
                text = Joined(*c);
            fprintf(f_, "  %s\n", text.c_str());
        } else if (c->type == Type::List) {
            RenderList(*c, indent);
        } else {
            RenderSection(*c, indent, false);
        }
    }
}

void Writer::RenderList(const Node &n, size_t indent) {
    Indent(indent);
    fprintf(f_, "%s\n", Label(n.key).c_str());
    if (n.children.empty()) {
        Indent(indent + 2);
        fputs("(none)\n", f_);
        return;
    }

    bool table = std::all_of(n.children.begin(), n.children.end(), [](const auto &c) { return c->type == Type::Row; });
    if (table) {
        RenderTable(n, indent + 2);
        return;
    }

    // Blocks: each item is titled by its first value, the rest aligned beneath it.
    for (const auto &item : n.children) {
        if (item->type != Type::Section) {
            Indent(indent + 2);
            fprintf(f_, "- %s\n", item->text.c_str());
            continue;
        }
        Node rest;
        rest.type = Type::Section;
        std::string title = "-";
        bool first = true;
        for (const auto &c : item->children) {
            if (first && c->type == Type::Value) {
                title = c->text;
                first = false;
                continue;
            }
            auto copy = std::make_unique<Node>();
            copy->type = c->type;
            copy->key = c->key;
            copy->text = c->text;
            // Limit: only values are copied, so a container nested in a block item renders without its children.
            rest.children.push_back(std::move(copy));
        }
        Indent(indent + 2);
        fprintf(f_, "%s\n", title.c_str());
        RenderBody(rest, indent + 4);
    }
}

constexpr size_t COLUMN_GAP = 2;

void Writer::RenderTable(const Node &n, size_t indent) {
    std::vector<std::string> columns;
    for (const auto &row : n.children) {
        for (const auto &cell : row->children) {
            if (std::find(columns.begin(), columns.end(), cell->key) == columns.end())
                columns.push_back(cell->key);
        }
    }

    auto cellText = [](const Node &row, const std::string &key) -> std::string {
        for (const auto &cell : row.children) {
            if (cell->key == key)
                return cell->text;
        }
        return "";
    };

    std::vector<size_t> widths;
    for (const auto &col : columns) {
        size_t w = Label(col).size();
        for (const auto &row : n.children)
            w = std::max(w, cellText(*row, col).size());
        widths.push_back(w);
    }

    auto printRow = [&](const std::vector<std::string> &cells) {
        Indent(indent);
        for (size_t i = 0; i < cells.size(); i++) {
            bool last = i + 1 == cells.size();
            fputs(cells[i].c_str(), f_);
            if (!last)
                Indent(widths[i] - cells[i].size() + COLUMN_GAP);
        }
        fputc('\n', f_);
    };

    std::vector<std::string> header, rule;
    for (size_t i = 0; i < columns.size(); i++) {
        header.push_back(Label(columns[i]));
        rule.push_back(std::string(widths[i], '-'));
    }
    printRow(header);
    printRow(rule);
    for (const auto &row : n.children) {
        std::vector<std::string> cells;
        for (const auto &col : columns)
            cells.push_back(cellText(*row, col));
        printRow(cells);
    }
}
