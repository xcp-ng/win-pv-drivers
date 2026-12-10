#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

// Pretty-printing report writer.
//
// Callers describe a tree; each top-level section is rendered when it closes:
//  - Object/Inline: a titled section whose values print as aligned "label   value" rows;
//  - Array of Inline objects: a table with one column per key;
//  - Array of Objects: one block per item, titled by the item's first value;
//  - Array of scalars: a comma-separated value.
class Writer {
public:
    explicit Writer(FILE *f);
    ~Writer();

    void Begin();
    void End();

    // Containers. Close() ends the innermost one.
    void Object(const char *key);
    void Inline(const char *key);
    void Array(const char *key);
    void Close();

    void Str(const char *key, const char *value); // NULL renders as "unknown"
    void Str(const char *key, const std::string &value);
    void U64(const char *key, uint64_t value);
    void I64(const char *key, int64_t value);
    void Hex(const char *key, uint64_t value, int digits = 8);
    void Bool(const char *key, bool value);
    void Tri(const char *key, int value); // < 0 renders as "unknown"
    void Dbl(const char *key, double value, int precision = 1);
    void Null(const char *key);

private:
    enum class Type { Section, List, Row, Value };
    struct Node {
        Type type;
        std::string key;
        std::string text;
        bool block = false; // a Section that is an item of a List
        std::vector<std::unique_ptr<Node>> children;
    };

    void Open(const char *key, bool inlineObject, bool array);
    void Add(const char *key, const std::string &text);

    void Indent(size_t n);
    static std::string Label(const std::string &key);
    static bool IsScalarList(const Node &n);
    static std::string Joined(const Node &n);
    void RenderSection(const Node &n, size_t indent, bool topLevel);
    void RenderBody(const Node &n, size_t indent);
    void RenderList(const Node &n, size_t indent);
    void RenderTable(const Node &n, size_t indent);

    FILE *f_;
    std::unique_ptr<Node> root_;
    std::vector<Node *> stack_;
};
