#pragma once

#include "node.h"

struct MethodDef;
// this->callback(...) for a webcc event in evt
std::string generate_event_call(const MethodDef& event_method, const std::string& handle_type,
                                const std::string& callback, const std::string& evt);
std::string event_call_args(const MethodDef& event_method, const std::string& handle_type,
                            const std::string& callback, size_t skip, const std::string& evt);

struct IntLiteral : Expression {
    int64_t value;
    bool big = false;   // past INT64_MAX: value holds the uint64's bits, and it's a uint64
    explicit IntLiteral(int64_t v, bool big = false) : value(v), big(big){}
    std::string to_webcc() override;
    bool is_static() override { return true; }
};

struct FloatLiteral : Expression {
    double value;
    explicit FloatLiteral(double v) : value(v){}
    std::string to_webcc() override;
    bool is_static() override { return true; }
};

struct BoolLiteral : Expression {
    bool value;
    explicit BoolLiteral(bool v) : value(v){}
    std::string to_webcc() override { return value ? "true" : "false"; }
    bool is_static() override { return true; }
};

struct StringLiteral : Expression {
    std::string value;
    bool is_template = false;  // true for backtick strings, false for double-quote strings
    explicit StringLiteral(const std::string& v, bool tmpl = false) : value(v), is_template(tmpl){}
    
    struct Part {
        bool is_expr;
        std::string content;
        std::unique_ptr<Expression> expr;  // ${...}, set by the parser
    };
    std::vector<Part> parts;

    // text and ${...} pieces, expr left empty
    static std::vector<Part> split(const std::string& value, bool is_template);
    const std::vector<Part>& parse() const { return parts; }
    std::string to_webcc() override;
    bool is_static() override;
    std::vector<Expression*> get_children() override;
};

struct Identifier : Expression {
    std::string raw_name() override;
    std::string name;
    explicit Identifier(const std::string& n) : name(n) {}
    std::string to_webcc() override;
    // Custom: adds this identifier as a dependency
    void collect_dependencies(std::set<std::string>& deps) override;
};

// Type literal expression (for passing types as arguments, e.g., Json.parse(User[], ...))
struct TypeLiteral : Expression {
    std::string type_name;  // e.g., "User" or "User[]"
    explicit TypeLiteral(const std::string& t) : type_name(t) {}
    std::string to_webcc() override { return type_name; }
    bool is_static() override { return true; }
};

// a side of == or != as C++, an array literal with its vector type
std::string comparison_side(Expression *e);
std::string binary_webcc(const std::string &a, const std::string &op, const std::string &b);

struct BinaryOp : Expression {
    std::unique_ptr<Expression> left;
    std::string op;
    std::unique_ptr<Expression> right;

    BinaryOp(std::unique_ptr<Expression> l, const std::string& o, std::unique_ptr<Expression> r);
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {left.get(), right.get()}; }
};

// Unified argument for function calls and component construction
// Supports both positional and named arguments with reference/move semantics
struct CallArg {
    std::string name;  // Empty for positional arguments
    std::unique_ptr<Expression> value;
    bool is_reference = false;
    bool is_move = false;
};

struct FunctionCall : Expression {
    std::string name;
    std::vector<CallArg> args;
    int line = 0;

    std::string receiver_type;  // set by the checker for obj.method() on a plain variable (a loop variable, a local): the codegen's symbol table only knows fields and params
    std::string source_text;    // expect(...): the condition as written, for the failure message
    const struct MethodDef *def_overload = nullptr;  // set by the checker: the def overload the argument types picked (Math.min on ints)
    explicit FunctionCall(const std::string& n) : name(n){}
    std::string args_to_string();
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override;
    // Custom: also handles object.method() dot notation
    void collect_dependencies(std::set<std::string>& deps) override;
    void collect_member_dependencies(std::set<MemberDependency>& member_deps) override;
};

bool dotted_member_read(const std::string& name, MemberDependency& out);

// "abc".at(0), (a + b).toString()
struct MethodCall : Expression {
    std::unique_ptr<Expression> receiver;
    std::string method;
    std::vector<CallArg> args;
    std::string receiver_type;  // set by the type checker
    int line = 0;

    MethodCall(std::unique_ptr<Expression> r, const std::string& m) : receiver(std::move(r)), method(m) {}
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override;
};

struct MemberAccess : Expression {
    std::string raw_name() override;
    std::unique_ptr<Expression> object;
    std::string member;

    MemberAccess(std::unique_ptr<Expression> obj, const std::string& mem);
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {object.get()}; }
    // Custom: adds this as a member dependency (object.member)
    void collect_member_dependencies(std::set<MemberDependency>& member_deps) override;
};

struct PostfixOp : Expression {
    std::unique_ptr<Expression> operand;
    std::string op;

    PostfixOp(std::unique_ptr<Expression> expr, const std::string& o);
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {operand.get()}; }
};

struct UnaryOp : Expression {
    std::string op;
    std::unique_ptr<Expression> operand;

    UnaryOp(const std::string& o, std::unique_ptr<Expression> expr);
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {operand.get()}; }
    bool is_static() override;
};

// Reference expression: &expr - explicitly passes by reference (borrow)
struct ReferenceExpression : Expression {
    std::unique_ptr<Expression> operand;

    ReferenceExpression(std::unique_ptr<Expression> expr) : operand(std::move(expr)) {}
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {operand.get()}; }
};

// Move expression: :expr - explicitly transfers ownership
struct MoveExpression : Expression {
    std::unique_ptr<Expression> operand;

    MoveExpression(std::unique_ptr<Expression> expr) : operand(std::move(expr)) {}
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {operand.get()}; }
};

struct TernaryOp : Expression {
    std::unique_ptr<Expression> condition;
    std::unique_ptr<Expression> true_expr;
    std::unique_ptr<Expression> false_expr;

    TernaryOp(std::unique_ptr<Expression> cond, std::unique_ptr<Expression> t, std::unique_ptr<Expression> f);
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {condition.get(), true_expr.get(), false_expr.get()}; }
    bool is_static() override;
};

struct ArrayLiteral : Expression {
    std::vector<std::unique_ptr<Expression>> elements;
    std::string element_type;  // Inferred or specified type of elements
    bool named = false;        // written with its type: a generic parameter can't deduce from a bare brace list

    ArrayLiteral() = default;
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override;
    bool is_static() override;
    
    // Propagate element type to anonymous struct literals (ComponentConstruction with empty name)
    void propagate_element_type(const std::string& type);
};

// Fixed-size array repeat initializer: [value; count] e.g., [0; 100] or [0; NUM_ITEMS]
struct ArrayRepeatLiteral : Expression {
    std::unique_ptr<Expression> value;  // The value to repeat
    std::unique_ptr<Expression> count;  // Count expression (must be compile-time constant integer)
    std::string target;                 // outside a declaration: the array type of where it goes, when known

    ArrayRepeatLiteral() = default;
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {value.get(), count.get()}; }
    bool is_static() override;
};

struct IndexAccess : Expression {
    std::string raw_name() override;
    std::unique_ptr<Expression> array;
    std::unique_ptr<Expression> index;

    IndexAccess(std::unique_ptr<Expression> arr, std::unique_ptr<Expression> idx);
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override { return {array.get(), index.get()}; }
};

// Enum value access: Mode::Idle or App.Mode::Idle
struct EnumAccess : Expression {
    std::string enum_name;      // e.g., "Mode"
    std::string value_name;     // e.g., "Idle"
    std::string component_name; // e.g., "App" (empty for local/global enums)

    EnumAccess(const std::string& enum_n, const std::string& val_n, const std::string& comp_n = "")
        : enum_name(enum_n), value_name(val_n), component_name(comp_n) {}
    std::string to_webcc() override;
    bool is_static() override { return true; }
};

// ComponentArg is now an alias for CallArg for backwards compatibility
using ComponentArg = CallArg;

// Component construction expression: NetworkManager(&url = currentUrl, port := 8080)
// Also supports positional args: NetworkManager(&value, :value, value)
struct ComponentConstruction : Expression {
    std::string component_name;
    std::vector<CallArg> args;
    // a component's, set by the type checker: its props in declaration order, and each arg's
    // index in them (positional args fill them in order, named ones by name)
    std::vector<std::string> props;
    std::vector<int> arg_props;

    explicit ComponentConstruction(const std::string& name) : component_name(name) {}
    std::string cpp_type();
    std::string to_webcc() override;
    std::vector<Expression*> get_children() override;
};

// Match pattern for pattern matching in match expressions
// Supports: enum patterns (Role::Admin), pod patterns (User{name = "x"}), 
// pod capture patterns (User{name}), literal patterns (42, "hello"), and else (default) pattern
struct MatchPattern {
    enum class Kind {
        Literal,    // Direct value match: 42, "hello", true
        Enum,       // EnumType::Value
        Pod,        // PodType{field = value, ...} or PodType{field, ...} (capture/binding)
        Variant,    // Variant(arg, ...) e.g., Success(User user, Meta meta)
        Else        // else (default case)
    };
    
    Kind kind = Kind::Else;
    std::string type_name;  // Enum or Pod type name (empty for Else/Literal)
    std::string enum_value; // For Kind::Enum, the enum variant name
    std::unique_ptr<Expression> literal_value;  // For Kind::Literal, the value to match
    
    // For Kind::Pod: field patterns - name is field name, value is the match expression 
    // (nullptr means capture/bind the field to a local variable)
    struct FieldPattern {
        std::string name;
        std::unique_ptr<Expression> value;  // nullptr for binding pattern like User{name}
    };
    std::vector<FieldPattern> fields;

    // For Kind::Variant: typed bindings in constructor-like patterns
    struct VariantBinding {
        std::string type;
        std::string name;
    };
    std::vector<VariantBinding> variant_bindings;
    
    MatchPattern() = default;
    MatchPattern(MatchPattern&&) = default;
    MatchPattern& operator=(MatchPattern&&) = default;
};

// A single arm in a match expression
struct MatchArm {
    MatchPattern pattern;
    std::unique_ptr<Expression> body;
    int line = 0;
    
    MatchArm() = default;
    MatchArm(MatchArm&&) = default;
    MatchArm& operator=(MatchArm&&) = default;
};

// Match expression: match (subject) { pattern => result, ... }
struct MatchExpr : Expression {
    std::unique_ptr<Expression> subject;
    std::vector<MatchArm> arms;
    int line = 0;
    // set by the type checker, arms can deduce to different C++ types
    std::string result_type;

    MatchExpr() = default;
    std::string to_webcc() override;
    std::string to_statement();
    void collect_dependencies(std::set<std::string>& deps) override;
    bool is_static() override;
    std::vector<ASTNode*> get_child_nodes() override {
        std::vector<ASTNode*> nodes;
        nodes.push_back(subject.get());
        for (auto& arm : arms) nodes.push_back(arm.body.get());
        return nodes;
    }
};

// Block expression for match arm bodies that contain statements
// Generated as an IIFE expression so it can be used where an expression is required.
// b => b.id == 7: an inline function handed to an array method (indexOf, contains, remove,
// filter, count, any, all). It runs inside the call and is never stored, so it may read
// anything in scope; the compiler puts its body straight into the loop. Anywhere else it
// is an error: a function to keep is a method, passed as &name
struct LambdaExpr : Expression {
    std::string param;
    std::unique_ptr<Expression> body;
    std::string param_type;   // the array's element type, set by the type checker
    bool placed = false;      // an array method took it (the type checker says)
    int line = 0;

    std::string to_webcc() override;
    void collect_dependencies(std::set<std::string>& deps) override;
    void collect_member_dependencies(std::set<MemberDependency>& member_deps) override;
    bool is_static() override { return false; }
    std::vector<Expression*> get_children() override { return {body.get()}; }
};

struct BlockExpr : Expression {
    std::vector<std::unique_ptr<Statement>> statements;

    std::string to_webcc() override;
    void collect_dependencies(std::set<std::string>& deps) override;
    bool is_static() override { return false; }
    std::vector<ASTNode*> get_child_nodes() override {
        std::vector<ASTNode*> nodes;
        for (auto& s : statements) nodes.push_back(s.get());
        return nodes;
    }
};
