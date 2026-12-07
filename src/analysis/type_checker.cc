#include "type_checker.h"
#include "../defs/def_parser.h"
#include "../cli/error.h"
#include <iostream>
#include <algorithm>
#include <set>
#include <functional>
#include <cctype>

// T / T[] in a builtin array method's return type, as the element type
static std::string array_method_type(const std::string &declared, const std::string &array_type)
{
    if (declared.empty()) return "void";
    std::string t = normalize_type(array_type);
    size_t open = t.rfind('[');
    std::string elem = open == std::string::npos ? t : t.substr(0, open);
    if (declared == "T") return elem;
    if (declared == "T[]") return elem + "[]";
    return normalize_type(declared);
}

// Global set of known enum type names (populated during validation)
static std::set<std::string> g_enum_types;
// Global map of known data types to their field names (for Meta.has(Type.field))
static std::map<std::string, std::set<std::string>> g_data_type_fields;
// a union's alternatives (the pod names), by the union's name and its module-qualified name;
// an alternative converts to its union
static std::map<std::string, std::set<std::string>> g_union_alts;
// global pod name -> the modules that define one ("" for files without a module line)
static std::map<std::string, std::set<std::string>> g_pod_modules;
// the module whose code is being checked ("" for the default one)
static std::string g_ctx_module;
// Global map of known data types to their field types (for member access type inference)
static std::map<std::string, std::map<std::string, std::string>> g_data_type_field_types;

// Forward declarations
std::string normalize_type(const std::string &type);
bool is_compatible_type(const std::string &source, const std::string &target);
std::string infer_expression_type(Expression *expr, const std::map<std::string, std::string> &scope);
static bool literal_fits(Expression *expr, const std::string &target);

// a match whose block arms don't yield is no value: say how it gets one
static std::string yield_hint(Expression *init, const std::string &got)
{
    if (got == "void" && dynamic_cast<MatchExpr *>(init))
        return ". A match gives a value through 'yield <expr>;' in its block arms";
    return "";
}

// [v; n] outside a declaration takes the array type of the place it goes: a field, an argument,
// a return, the left side of an assignment
static void aim_repeat(Expression *expr, const std::string &target)
{
    if (auto *r = dynamic_cast<ArrayRepeatLiteral *>(expr))
        r->target = target;
}

static std::string extract_base_type(const std::string &type)
{
    std::string base = type;

    if (base.ends_with("[]"))
    {
        base = base.substr(0, base.length() - 2);
    }
    else if (auto pos = base.rfind('['); pos != std::string::npos && base.back() == ']')
    {
        base = base.substr(0, pos);
    }

    if (auto pos = base.find("::"); pos != std::string::npos)
    {
        base = base.substr(pos + 2);
    }

    return base;
}

static bool is_function_value_type(const std::string &type)
{
    return type.rfind("coi::function<", 0) == 0 || type.rfind("webcc::function<", 0) == 0;
}

// Check if type is a map type (ValueType[KeyType]) and extract key/value types
// Returns {value_type, key_type} or {"", ""} if not a map
static std::pair<std::string, std::string> extract_map_types(const std::string &type)
{
    // Not a map if it ends with [] (dynamic array)
    if (type.ends_with("[]"))
        return {"", ""};
    
    size_t bracket_pos = type.rfind('[');
    if (bracket_pos == std::string::npos || type.back() != ']')
        return {"", ""};
    
    std::string bracket_content = type.substr(bracket_pos + 1, type.length() - bracket_pos - 2);
    
    // If bracket content is all digits, it's a fixed-size array, not a map
    bool is_number = !bracket_content.empty() && 
        std::all_of(bracket_content.begin(), bracket_content.end(), ::isdigit);
    if (is_number)
        return {"", ""};
    
    // It's a map: ValueType[KeyType]
    std::string value_type = type.substr(0, bracket_pos);
    std::string key_type = bracket_content;
    return {value_type, key_type};
}

static void validate_data_fields_no_copy(const std::vector<std::unique_ptr<DataDef>> &data_defs)
{
    for (const auto &data_def : data_defs)
    {
        for (const auto &field : data_def->fields)
        {
            std::string base_type = extract_base_type(normalize_type(field.type));
            if (DefSchema::instance().is_nocopy(base_type))
            {
                ErrorHandler::type_error(
                    "Data type '" + data_def->name + "' cannot contain no-copy field '" + field.name +
                    "' of type '" + field.type + "'. Data types are value types (copyable) and cannot contain "
                    "no-copy types like Canvas, Audio, WebSocket, etc.");
                exit(1);
            }
        }
    }
}

// a field's default fits its type: float pupil = 1.0, string name = "x", int[] ids = [1, 2]
static void check_data_field_defaults(const std::vector<std::unique_ptr<DataDef>> &data_defs)
{
    for (const auto &data_def : data_defs)
    {
        if (!data_def->type_params.empty())
            continue;
        if (!data_def->source_file.empty())
            ErrorHandler::current_file = data_def->source_file;
        for (const auto &field : data_def->fields)
        {
            if (!field.value)
                continue;
            std::string type = normalize_type(field.type);
            if (auto *lit = dynamic_cast<ArrayLiteral *>(field.value.get()); lit && type.ends_with("[]"))
                lit->propagate_element_type(type.substr(0, type.size() - 2));
            aim_repeat(field.value.get(), type);
            std::string got = infer_expression_type(field.value.get(), {});
            if (got != "unknown" && !is_compatible_type(got, type) && !literal_fits(field.value.get(), type))
            {
                ErrorHandler::type_error("Field '" + field.name + "' of '" + data_def->name + "' is '" + type +
                    "' but its default is '" + got + "'");
                exit(1);
            }
        }
    }
}

// Validate positional arguments against component parameters (used by router and could be used for constructor calls)
// Returns error message if validation fails, empty string on success
static std::string validate_component_args(
    const std::vector<CallArg> &args,
    const std::vector<std::unique_ptr<ComponentParam>> &params,
    const std::string &component_name,
    const std::string &context_desc,  // e.g., "Route '/dashboard'" or "Component 'App'"
    int line,
    const std::map<std::string, std::string> &scope = {})
{
    size_t arg_count = args.size();
    size_t param_count = params.size();

    if (arg_count != param_count)
    {
        return context_desc + " passes " + std::to_string(arg_count) + 
            " argument(s) to component '" + component_name + "' but it expects " + 
            std::to_string(param_count) + " parameter(s) at line " + std::to_string(line);
    }

    for (size_t i = 0; i < arg_count; ++i)
    {
        const auto &arg = args[i];
        const auto &param = params[i];

        // With CallArg, is_reference is explicit
        bool is_reference = arg.is_reference;

        // Get the argument name for helpful error messages
        std::string arg_name = "argument";
        if (auto *id = dynamic_cast<Identifier*>(arg.value.get()))
            arg_name = id->name;

        // Callback parameters (def name : returnType) require & prefix
        if (param->is_callback)
        {
            if (!is_reference)
            {
                return context_desc + ": callback parameter '" + param->name + 
                    "' requires '&' prefix. Use '&" + arg_name + "' instead of '" + arg_name + 
                    "' at line " + std::to_string(line);
            }
        }
        // Reference parameters (Type& name) require & prefix
        else if (param->is_reference)
        {
            if (!is_reference)
            {
                return context_desc + ": parameter '" + param->name + 
                    "' is a reference and requires '&' prefix. Use '&" + arg_name + 
                    "' at line " + std::to_string(line);
            }
        }
        // Non-reference, non-callback: validate types if scope provided
        else if (!scope.empty())
        {
            std::string arg_type = infer_expression_type(arg.value.get(), scope);
            std::string expected_type = normalize_type(param->type);
            aim_repeat(arg.value.get(), expected_type);
            if (arg_type != "unknown" && !is_compatible_type(arg_type, expected_type) && !literal_fits(arg.value.get(), expected_type))
            {
                return context_desc + ": argument " + std::to_string(i + 1) + " ('" + arg_name + 
                    "') expects type '" + expected_type + "' but got '" + arg_type + 
                    "' at line " + std::to_string(line);
            }
        }
    }

    return "";  // Success
}

// Validate a route against its target component: bind each ':' path segment to a
// same-named component param (must be a URL-representable primitive), fill the
// remaining params from the explicit args, and record the constructor fill order
// on the route for codegen. Returns an error message, or "" on success.
static std::string validate_route(
    RouteEntry &route,
    const std::vector<std::unique_ptr<ComponentParam>> &params,
    const std::string &component_name,
    int line)
{
    const std::string context = "Route '" + route.path + "'";

    std::map<std::string, int> path_param_idx;
    for (size_t i = 0; i < route.path_params.size(); ++i)
        path_param_idx[route.path_params[i].name] = static_cast<int>(i);

    std::set<std::string> matched_path_params;
    route.ctor_order.clear();
    int explicit_idx = 0;

    for (const auto &param : params)
    {
        auto it = path_param_idx.find(param->name);
        if (it != path_param_idx.end())
        {
            // Supplied by the URL. Restrict to types a URL segment can represent,
            // and store the category codegen parses to (int aliases to int32, etc.).
            std::string canonical = normalize_type(param->type);
            std::string category;
            if (canonical == "string")
                category = "string";
            else if (canonical == "bool")
                category = "bool";
            else if (canonical == "int32")
                category = "int";
            else
            {
                return context + ": route parameter ':" + param->name + "' binds to parameter '" +
                    param->name + "' of type '" + param->type + "', but route parameters must be " +
                    "string, int, or bool at line " + std::to_string(line);
            }
            route.path_params[it->second].type = category;
            route.ctor_order.push_back({true, it->second});
            matched_path_params.insert(param->name);
        }
        else
        {
            // Supplied by an explicit argument, in declaration order; past the last one, a
            // parameter with a default takes it, as in any other construction
            if (explicit_idx >= static_cast<int>(route.args.size()) && param->default_value)
            {
                route.ctor_order.push_back({false, 0, param->default_value.get()});
                continue;
            }
            if (explicit_idx >= static_cast<int>(route.args.size()))
            {
                return context + " does not supply a value for parameter '" + param->name +
                    "' of component '" + component_name + "' (not a route parameter, and no argument given) at line " +
                    std::to_string(line);
            }
            const auto &arg = route.args[explicit_idx];
            std::string arg_name = "argument";
            if (auto *id = dynamic_cast<Identifier *>(arg.value.get()))
                arg_name = id->name;
            if (param->is_callback && !arg.is_reference)
                return context + ": callback parameter '" + param->name + "' requires '&' prefix. Use '&" +
                    arg_name + "' at line " + std::to_string(line);
            if (param->is_reference && !arg.is_reference)
                return context + ": parameter '" + param->name + "' is a reference and requires '&' prefix. Use '&" +
                    arg_name + "' at line " + std::to_string(line);
            route.ctor_order.push_back({false, explicit_idx});
            explicit_idx++;
        }
    }

    // Every ':' segment must resolve to a component param.
    for (const auto &pp : route.path_params)
    {
        if (!matched_path_params.count(pp.name))
        {
            return context + ": path parameter ':" + pp.name + "' has no matching parameter named '" +
                pp.name + "' in component '" + component_name + "' at line " + std::to_string(line);
        }
    }

    // No leftover explicit args.
    if (explicit_idx != static_cast<int>(route.args.size()))
    {
        return context + " passes " + std::to_string(route.args.size()) + " argument(s) to component '" +
            component_name + "' but only " + std::to_string(explicit_idx) +
            " non-route parameter(s) remain at line " + std::to_string(line);
    }

    return "";
}

// Check if a type is a known enum type
static bool is_enum_type(const std::string &t) {
    // Check direct match
    if (g_enum_types.count(t))
        return true;
    // Check qualified name (Component.EnumName) - extract enum name
    size_t dot_pos = t.find('.');
    if (dot_pos != std::string::npos) {
        std::string enum_name = t.substr(dot_pos + 1);
        return g_enum_types.count(enum_name) > 0;
    }
    return false;
}

// page.blocks, r.servers: the type at the end of a path of pod fields from a variable in
// scope; "" when a step isn't a pod field
static std::string get_data_field_type(const std::string& type_name, const std::string& field_name);
std::string normalize_type(const std::string &type);
static std::string member_path_type(const std::string &path, const std::map<std::string, std::string> &scope)
{
    size_t dot = path.find('.');
    if (dot == std::string::npos || !scope.count(path.substr(0, dot)))
        return "";
    std::string type = normalize_type(scope.at(path.substr(0, dot)));
    size_t pos = dot + 1;
    while (true)
    {
        size_t next = path.find('.', pos);
        std::string seg = path.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        std::string t = get_data_field_type(type, seg);
        if (t.empty())
            return "";
        type = normalize_type(t);
        if (next == std::string::npos)
            return type;
        pos = next + 1;
    }
}

// A pod named without its module: from code in a module that has a pod of that name, it's that
// one. Two modules may each have their own Run; the bare name is registered for whichever came
// last, the module's own under Module_Run
static const Component *g_ctx_component = nullptr;
// a component's own pod comes first too: two components may each have a TestStruct
static std::string pod_key(const std::string &t)
{
    if (t.find("::") != std::string::npos || t.find('.') != std::string::npos)
        return t;
    if (g_ctx_component)
        for (const auto &d : g_ctx_component->data)
            if (d->name == t)
                return g_ctx_module.empty() ? g_ctx_component->name + "_" + t
                                            : g_ctx_module + "_" + g_ctx_component->name + "_" + t;
    if (g_ctx_module.empty())
        return t;
    std::string own = g_ctx_module + "_" + t;
    return g_data_type_fields.count(own) ? own : t;
}

// Check if a type is a known data type
static bool is_data_type(const std::string &raw) {
    std::string t = pod_key(raw);
    if (g_data_type_fields.count(t))
        return true;
    size_t dot_pos = t.find('.');
    if (dot_pos != std::string::npos) {
        std::string module_qualified = t;
        std::replace(module_qualified.begin(), module_qualified.end(), '.', '_');
        return g_data_type_fields.count(module_qualified) > 0;
    }
    return false;
}

// Check if a field exists on a known data type
static bool has_data_field(const std::string& raw, const std::string& field_name) {
    std::string type_name = pod_key(raw);
    auto it = g_data_type_fields.find(type_name);
    if (it != g_data_type_fields.end() && it->second.count(field_name)) {
        return true;
    }

    size_t dot_pos = type_name.find('.');
    if (dot_pos != std::string::npos) {
        std::string module_qualified = type_name;
        std::replace(module_qualified.begin(), module_qualified.end(), '.', '_');
        auto mit = g_data_type_fields.find(module_qualified);
        if (mit != g_data_type_fields.end() && mit->second.count(field_name)) {
            return true;
        }
    }

    return false;
}

// a pod read or written by a field it doesn't have: said here, not as a C++ error later
static void require_data_field(const std::string& type, const std::string& field, int line) {
    if (has_data_field(type, field))
        return;
    std::string key = pod_key(type);
    auto it = g_data_type_fields.find(key);
    if (it == g_data_type_fields.end()) {
        std::string q = key;
        std::replace(q.begin(), q.end(), '.', '_');
        it = g_data_type_fields.find(q);
    }
    std::string known;
    if (it != g_data_type_fields.end())
        for (const auto& f : it->second)
            known += (known.empty() ? "" : ", ") + f;
    ErrorHandler::type_error("'" + type + "' has no field '" + field + "'" +
        (known.empty() ? "" : " (fields: " + known + ")"), line);
    exit(1);
}

// int8 x = 127: a literal fits any type that holds its value
static bool literal_fits(Expression *expr, const std::string &target)
{
    int64_t v = 0;
    bool neg = false;
    if (auto *u = dynamic_cast<UnaryOp *>(expr); u && u->op == "-")
    {
        expr = u->operand.get();
        neg = true;
    }
    std::string t = normalize_type(target);
    if (dynamic_cast<FloatLiteral *>(expr))
        return t == "float32" || t == "float64";
    auto *lit = dynamic_cast<IntLiteral *>(expr);
    if (!lit)
        return false;
    if (lit->big)
        return t == "uint64" && !neg;
    v = neg ? -lit->value : lit->value;
    if (t == "float32" || t == "float64" || t == "int64")
        return true;
    static const std::map<std::string, std::pair<int64_t, int64_t>> ranges = {
        {"int8", {-128, 127}}, {"int16", {-32768, 32767}}, {"int32", {INT32_MIN, INT32_MAX}},
        {"uint8", {0, 255}}, {"uint16", {0, 65535}}, {"uint32", {0, UINT32_MAX}}, {"uint64", {0, INT64_MAX}}};
    auto it = ranges.find(t);
    return it != ranges.end() && v >= it->second.first && v <= it->second.second;
}

static bool is_known_type(std::string t, const std::vector<std::string> &type_params);

// what Json.stringify can write; generic params count as fine
static std::string strip_module_prefix(const std::string &type);

static bool is_json_type(const std::string &raw, int depth = 0)
{
    std::string t = normalize_type(raw);
    static const std::set<std::string> scalars = {
        "string", "bool", "int8", "int16", "int32", "int64",
        "uint8", "uint16", "uint32", "uint64", "float32", "float64", "unknown"};
    if (scalars.count(t) || is_enum_type(t) || depth > 16)
        return true;
    if (t.ends_with("[]"))
        return is_json_type(t.substr(0, t.size() - 2), depth + 1);
    auto [map_val, map_key] = extract_map_types(t);
    if (!map_val.empty())
        return is_json_type(map_val, depth + 1);
    size_t br = t.rfind('[');
    if (br != std::string::npos && t.back() == ']')
        return is_json_type(t.substr(0, br), depth + 1);
    std::string base = pod_key(t.substr(0, t.find('<')));
    auto it = g_data_type_field_types.find(base);
    if (it == g_data_type_field_types.end() && base.find("::") != std::string::npos)
    {
        // "Admin::Body" is registered as Admin_Body (and as Body)
        std::string qualified = base;
        for (size_t p; (p = qualified.find("::")) != std::string::npos;)
            qualified.replace(p, 2, "_");
        it = g_data_type_field_types.find(qualified);
        if (it == g_data_type_field_types.end())
            it = g_data_type_field_types.find(strip_module_prefix(base));
    }
    if (it == g_data_type_field_types.end())
        return !is_known_type(t, {});
    for (const auto &[name, field_type] : it->second)
        if (!is_json_type(field_type, depth + 1))
            return false;
    return true;
}

// Get the type of a field on a known data type (returns empty string if not found)
static std::string get_data_field_type(const std::string& raw, const std::string& field_name) {
    std::string type_name = pod_key(raw);
    auto it = g_data_type_field_types.find(type_name);
    if (it != g_data_type_field_types.end()) {
        auto fit = it->second.find(field_name);
        if (fit != it->second.end()) {
            return fit->second;
        }
    }

    // Module.Pod or Module::Pod: kept as Module_Pod
    std::string module_qualified = type_name;
    for (size_t p; (p = module_qualified.find("::")) != std::string::npos;)
        module_qualified.replace(p, 2, "_");
    std::replace(module_qualified.begin(), module_qualified.end(), '.', '_');
    if (module_qualified != type_name) {
        auto mit = g_data_type_field_types.find(module_qualified);
        if (mit != g_data_type_field_types.end()) {
            auto fit = mit->second.find(field_name);
            if (fit != mit->second.end()) {
                return fit->second;
            }
        }
    }

    return "";
}

// Convert normalized type back to user-friendly display name for error messages
static std::string display_type_name(const std::string &normalized_type)
{
    // Check all types to find one that aliases to this normalized type
    for (const auto &[name, type_def] : DefSchema::instance().types())
    {
        if (!type_def.alias_of.empty() && type_def.alias_of == normalized_type)
        {
            return name;  // Return the alias name (e.g., "int" instead of "int32")
        }
    }
    return normalized_type;
}

std::string normalize_type(const std::string &type)
{
    // Handle Component.EnumName type syntax - extract just the enum name for comparison
    // App.Mode and Mode should both normalize to the same thing when in the same scope
    if (type.find('.') != std::string::npos)
    {
        // Keep the full qualified name for type checking
        return type;
    }
    // Handle dynamic array types: T[]
    if (type.ends_with("[]"))
    {
        std::string elem_type = type.substr(0, type.length() - 2);
        return normalize_type(elem_type) + "[]";
    }
    // Handle fixed-size array types: T[N] and map types: V[K]
    size_t bracket_pos = type.rfind('[');
    if (bracket_pos != std::string::npos && type.back() == ']')
    {
        std::string bracket_content = type.substr(bracket_pos + 1, type.length() - bracket_pos - 2);
        bool is_number = !bracket_content.empty() && std::all_of(bracket_content.begin(), bracket_content.end(), ::isdigit);
        std::string elem_type = type.substr(0, bracket_pos);
        if (is_number)
        {
            // Fixed-size array: int[10]
            return normalize_type(elem_type) + "[" + bracket_content + "]";
        }
        else
        {
            // Map type: int[string] -> normalize both key and value types
            return normalize_type(elem_type) + "[" + normalize_type(bracket_content) + "]";
        }
    }
    
    // Resolve type aliases from schema (e.g., int -> int32, float -> float64)
    std::string resolved = DefSchema::instance().resolve_alias(type);
    
    // Return the resolved type (canonical form)
    return resolved;
}

bool is_compatible_type(const std::string &source, const std::string &target)
{
    if (source == target)
        return true;
    if (source == "unknown" || target == "unknown")
        return true;

    // "Geo::Point" from outside and "Point" inside Geo name the same pod (also as Geo::Point[] etc.)
    auto unqualified = [](const std::string &t) -> std::string {
        size_t d = t.find("::");
        if (d == std::string::npos)
            return t;
        std::string prefix = t.substr(0, d);
        if (prefix == "webcc" || prefix == "coi" || prefix == "std")
            return t;
        for (char c : prefix)
            if (!std::isalnum((unsigned char)c) && c != '_')
                return t;
        return t.substr(d + 2);
    };
        if (unqualified(source) == unqualified(target))
        return true;

    // a union takes any of its alternatives: Message m = Pointer{...}
    {
        auto it = g_union_alts.find(unqualified(target));
        if (it == g_union_alts.end())
        {
            std::string u = target;
            size_t pos;
            while ((pos = u.find("::")) != std::string::npos)
                u.replace(pos, 2, "_");
            it = g_union_alts.find(u);
        }
        if (it != g_union_alts.end() && it->second.count(unqualified(source)))
            return true;
    }


    // Handle Component.EnumName type compatibility
    // App.Mode should be compatible with Mode (when Mode is from App's shared enum)
    auto extract_enum_name = [](const std::string &t) -> std::string {
        size_t dot_pos = t.find('.');
        if (dot_pos != std::string::npos) {
            return t.substr(dot_pos + 1);
        }
        return t;
    };
    
    // If either is a qualified enum type, compare the enum names
    if (source.find('.') != std::string::npos || target.find('.') != std::string::npos) {
        std::string src_enum = extract_enum_name(source);
        std::string tgt_enum = extract_enum_name(target);
        if (src_enum == tgt_enum)
            return true;
    }

    // Handle dynamic array type compatibility: T[]
    if (source.ends_with("[]") && target.ends_with("[]"))
    {
        std::string src_elem = source.substr(0, source.length() - 2);
        std::string tgt_elem = target.substr(0, target.length() - 2);
        return is_compatible_type(src_elem, tgt_elem);
    }
    // Allow unknown[] to match any array type (for empty array literals)
    if (source == "unknown[]" && target.ends_with("[]"))
        return true;

    // Handle map type compatibility: V[K]
    auto [src_map_val, src_map_key] = extract_map_types(source);
    auto [tgt_map_val, tgt_map_key] = extract_map_types(target);
    if (!src_map_val.empty() && !tgt_map_val.empty())
    {
        // Both are maps - check key and value types match
        return is_compatible_type(src_map_key, tgt_map_key) &&
               is_compatible_type(src_map_val, tgt_map_val);
    }

    // Handle fixed-size array type compatibility: T[N]
    // Extract element type and size from both source and target
    auto extract_fixed_array = [](const std::string &t) -> std::pair<std::string, std::string>
    {
        size_t bracket_pos = t.rfind('[');
        if (bracket_pos != std::string::npos && t.back() == ']' && !t.ends_with("[]"))
        {
            std::string size_str = t.substr(bracket_pos + 1, t.length() - bracket_pos - 2);
            std::string elem = t.substr(0, bracket_pos);
            return {elem, size_str};
        }
        return {"", ""};
    };

    auto [src_elem, src_size] = extract_fixed_array(source);
    auto [tgt_elem, tgt_size] = extract_fixed_array(target);

    if (!src_elem.empty() && !tgt_elem.empty())
    {
        // Both are fixed-size arrays - check element type and size match
        return src_size == tgt_size && is_compatible_type(src_elem, tgt_elem);
    }

    // Allow fixed-size array T[N] to be assigned to T[] declaration
    // (the actual type will be determined by VarDeclaration::to_webcc)
    if (!src_elem.empty() && target.ends_with("[]"))
    {
        std::string tgt_elem = target.substr(0, target.length() - 2);
        return is_compatible_type(src_elem, tgt_elem);
    }

    // Allow dynamic array literal T[] to be assigned to fixed-size array T[N]
    // (e.g., int[5] x = [1, 2, 3, 4, 5] - the literal infers as int[] but target is int[5])
    // Size validation happens at code generation time
    if (source.ends_with("[]") && !tgt_elem.empty())
    {
        std::string src_elem_type = source.substr(0, source.length() - 2);
        return is_compatible_type(src_elem_type, tgt_elem);
    }

    // Allow upcast (derived -> base), e.g., Canvas -> DOMElement
    if (DefSchema::instance().inherits_from(source, target))
        return true;
    // Allow downcast from base to derived types (e.g., DOMElement -> Canvas)
    // This is needed for getElementById which returns DOMElement but you know it's a Canvas/etc
    // Uses the HANDLE_INHERITANCE table to check if target derives from source
    if (DefSchema::instance().inherits_from(target, source))
        return true;
    // Numeric conversions
    if (source == "int32" && (target == "float64" || target == "float32" || target == "uint8"))
        return true;
    // widening
    if ((source == "int8" || source == "int16" || source == "int32" || source == "uint8" || source == "uint16" || source == "uint32") && target == "int64")
        return true;
    if ((source == "uint8" || source == "uint16" || source == "uint32") && target == "uint64")
        return true;
    if (source == "int64" && target == "float64")
        return true;
    if (source == "float64" && target == "float32")
        return true;  // Allow narrowing from float64 to float32
    if (source == "float32" && target == "float64")
        return true;  // Allow widening from float32 to float64
    // int32 can be assigned to unsigned types (for hex literals like 0x8B31)
    // C++ handles the conversion correctly
    if (source == "int32" && (target == "uint32" || target == "uint16" || target == "uint64"))
        return true;
    // int32 can be used as handle (for raw handle values)
    if (source == "int32" && DefSchema::instance().is_handle(target))
        return true;
    
    // Enum <-> int implicit conversions (only for known enum types)
    // Allow int -> enum (cast int to enum)
    if (source == "int32" && is_enum_type(target))
        return true;
    // Allow enum -> int (cast enum to int)
    if (is_enum_type(source) && target == "int32")
        return true;
    
    return false;
}

// top-level functions and the module/file/component being checked
static std::vector<const FunctionDef *> g_free_functions;
static const std::map<std::string, std::set<std::string>> *g_file_imports = nullptr;
static std::string g_ctx_file;
static bool g_ctx_test = false;   // checking a test block: expect() is allowed
static std::set<std::string> g_component_names;
static std::map<std::string, const Component *> g_components;   // by name, and Module_Name

static bool is_enum_type(const std::string &t);
static bool is_data_type(const std::string &t);

// a component's name, bare or module-qualified either way
bool is_component_name(const std::string &t)
{
    std::string flat = t;
    for (size_t pos; (pos = flat.find("::")) != std::string::npos;)
        flat.replace(pos, 2, "_");
    return g_component_names.count(t) || g_component_names.count(flat);
}

static bool is_known_type(std::string t, const std::vector<std::string> &type_params)
{
    while (!t.empty() && t.back() == ' ') t.pop_back();
    if (t.empty() || t.rfind("def", 0) == 0 || t.find("function<") != std::string::npos)
        return true;
    if (t.ends_with("[]"))
        return is_known_type(t.substr(0, t.size() - 2), type_params);
    if (size_t open = t.rfind('['); open != std::string::npos && t.back() == ']')
    {
        std::string inner = t.substr(open + 1, t.size() - open - 2);
        bool size = !inner.empty() && std::all_of(inner.begin(), inner.end(), ::isdigit);
        return is_known_type(t.substr(0, open), type_params) && (size || is_known_type(inner, type_params));
    }
    if (size_t lt = t.find('<'); lt != std::string::npos)
        t = t.substr(0, lt);
    if (std::find(type_params.begin(), type_params.end(), t) != type_params.end())
        return true;
    std::string flat = t;
    for (size_t pos; (pos = flat.find("::")) != std::string::npos;)
        flat.replace(pos, 2, "_");
    if (DefSchema::instance().lookup_type(t) || is_enum_type(t) || is_data_type(t) || is_data_type(flat) || is_component_name(t))
        return true;
    if (t.size() > 4 && t.ends_with("Meta"))
        return is_data_type(t.substr(0, t.size() - 4)) || is_data_type(flat.substr(0, flat.size() - 4));
    return t == "Meta";
}

static void check_known_type(const std::string &type, const std::vector<std::string> &type_params, int line)
{
    if (!is_known_type(type, type_params))
    {
        ErrorHandler::type_error("Unknown type '" + type + "'", line);
        exit(1);
    }
    // a pod from another module is named with its module: Geo::Point, not Point
    for (size_t i = 0; i < type.size();)
    {
        if (!std::isalpha((unsigned char)type[i]) && type[i] != '_') { i++; continue; }
        size_t j = i;
        while (j < type.size() && (std::isalnum((unsigned char)type[j]) || type[j] == '_')) j++;
        bool qualified = (j + 1 < type.size() && type[j] == ':' && type[j + 1] == ':') || (i >= 2 && type[i - 1] == ':' && type[i - 2] == ':');
        std::string word = type.substr(i, j - i);
        i = j;
        if (qualified || std::find(type_params.begin(), type_params.end(), word) != type_params.end())
            continue;
        auto it = g_pod_modules.find(word);
        if (it == g_pod_modules.end() || it->second.count(g_ctx_module) || it->second.count(""))
            continue;
        if (g_ctx_component)
        {
            bool local = false;
            for (const auto &d : g_ctx_component->data)
                if (d->name == word) local = true;
            if (local) continue;
        }
        std::string mod = *it->second.begin();
        ErrorHandler::type_error("Pod '" + word + "' is in module '" + mod + "', write '" + mod + "::" + word + "'", line);
        exit(1);
    }
}

// handler takes the event pod or a prefix of its fields, "" if ok
static std::string check_handler_signature(const FunctionDef &handler, const MethodParam &param, const std::string &call_name,
                                           const std::string &event_label, const std::string &pod)
{
    if (!pod.empty() && handler.params.size() == 1 && normalize_type(handler.params[0].type) == pod)
        return "";
    std::vector<std::string> want = callback_param_types(param.type);
    if (handler.params.size() > want.size())
        return "'" + call_name + "': '" + handler.name + "' takes " + std::to_string(handler.params.size()) +
               " parameter(s) but the '" + event_label + "' event has " + std::to_string(want.size()) +
               " (handlers may take fewer, not more" + (pod.empty() ? "" : ", or one " + pod) + ")";
    for (size_t i = 0; i < handler.params.size(); i++)
    {
        std::string have = normalize_type(handler.params[i].type);
        if (!is_compatible_type(normalize_type(want[i]), have))
            return "'" + call_name + "': parameter " + std::to_string(i + 1) + " of '" + handler.name + "' is '" +
                   handler.params[i].type + "' but the '" + event_label + "' event provides '" + want[i] + "'" +
                   (pod.empty() || i > 0 ? "" : " (or take one " + pod + ")");
    }
    return "";
}

static const FunctionDef *find_component_method(const std::string &name)
{
    if (g_ctx_component)
        for (const auto &m : g_ctx_component->methods)
            if (m.name == name)
                return &m;
    return nullptr;
}

// &handler for a schema callback param
static std::string check_schema_callback(const CallArg &arg, const MethodParam &param, const std::string &call_name,
                                         const std::string &event_label, const std::string &pod = "")
{
    std::string arg_name = "argument";
    if (auto *id = dynamic_cast<Identifier *>(arg.value.get()))
        arg_name = id->name;
    if (!arg.is_reference)
        return "'" + call_name + "': callback '" + event_label + "' requires '&' prefix. Use '&" + arg_name + "'";
    const FunctionDef *handler = find_component_method(arg_name);
    if (!handler)
        return "'" + call_name + "': callback '" + event_label + "' must name a method of this component, got '" + arg_name + "'";
    return check_handler_signature(*handler, param, call_name, event_label, pod);
}


static const FunctionDef *find_free_function(const std::string &module, const std::string &name)
{
    for (const auto *fn : g_free_functions)
    {
        if (fn->module_name == module && fn->name == name)
            return fn;
    }
    return nullptr;
}

// same file, same module, or imported
static bool is_free_function_accessible(const FunctionDef *fn)
{
    if (fn->source_file == g_ctx_file)
        return true;
    if (!fn->module_name.empty() && fn->module_name == g_ctx_module)
        return true;
    if (!g_file_imports || g_file_imports->empty())
        return true;
    auto it = g_file_imports->find(g_ctx_file);
    return it != g_file_imports->end() && it->second.count(fn->source_file) > 0;
}

// nullptr if not a top-level function or shadowed
static const FunctionDef *resolve_free_function(const std::string &name,
                                                const std::map<std::string, std::string> &scope,
                                                int line)
{
    if (name.empty() || name.find('.') != std::string::npos)
        return nullptr;

    size_t dcolon = name.find("::");
    if (dcolon != std::string::npos)
    {
        std::string module = name.substr(0, dcolon);
        std::string fn_name = name.substr(dcolon + 2);
        const FunctionDef *fn = find_free_function(module, fn_name);
        if (!fn)
        {
            ErrorHandler::type_error("Unknown function '" + name + "'", line);
            exit(1);
        }
        if (module != g_ctx_module && !fn->is_public)
        {
            ErrorHandler::type_error(
                "Function '" + fn_name + "' in module '" + module +
                "' is not public. Add 'pub' keyword to make it importable: pub def " + fn_name, line);
            exit(1);
        }
        if (!is_free_function_accessible(fn))
        {
            ErrorHandler::type_error("Function '" + name + "' is not directly imported", line);
            exit(1);
        }
        return fn;
    }

    if (!std::islower(static_cast<unsigned char>(name[0])) || scope.count(name))
        return nullptr;

    // The component's own method wins
    if (g_ctx_component)
    {
        for (const auto &m : g_ctx_component->methods)
        {
            if (m.name == name)
                return nullptr;
        }
    }

    if (const FunctionDef *fn = find_free_function(g_ctx_module, name))
    {
        if (!is_free_function_accessible(fn))
        {
            ErrorHandler::type_error("Function '" + name + "' is not directly imported", line);
            exit(1);
        }
        return fn;
    }

    for (const auto *fn : g_free_functions)
    {
        if (fn->name == name && !fn->module_name.empty())
        {
            ErrorHandler::type_error(
                "Function '" + name + "' is from module '" + fn->module_name + "'. Use '" +
                fn->module_name + "::" + name + "'", line);
            exit(1);
        }
    }
    return nullptr;
}

static bool mentions_type_param(const std::string &type, const std::vector<std::string> &type_params)
{
    if (type_params.empty())
        return false;
    std::string word;
    for (size_t i = 0; i <= type.size(); ++i)
    {
        char c = i < type.size() ? type[i] : ' ';
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
        {
            word += c;
            continue;
        }
        if (std::find(type_params.begin(), type_params.end(), word) != type_params.end())
            return true;
        word.clear();
    }
    return false;
}

// "Geo::Vec2" and "Vec2" name the same pod
static std::string strip_module_prefix(const std::string &type)
{
    size_t dcolon = type.find("::");
    return dcolon == std::string::npos ? type : type.substr(dcolon + 2);
}

// returns the result type
static std::string check_free_function_call(const FunctionDef *fn, FunctionCall *call,
                                            const std::map<std::string, std::string> &scope)
{
    if (call->args.size() != fn->params.size())
    {
        ErrorHandler::type_error(
            "Function '" + fn->name + "' expects " + std::to_string(fn->params.size()) +
            " argument(s) but got " + std::to_string(call->args.size()), call->line);
        exit(1);
    }

    for (size_t i = 0; i < call->args.size(); ++i)
    {
        const auto &arg = call->args[i];
        const auto &param = fn->params[i];
        bool is_function_param = is_function_value_type(param.type);
        bool arg_is_ref = arg.is_reference || dynamic_cast<ReferenceExpression *>(arg.value.get());
        bool arg_is_move = arg.is_move || dynamic_cast<MoveExpression *>(arg.value.get());

        if (arg_is_ref && !param.is_reference && !is_function_param)
        {
            ErrorHandler::type_error(
                "Argument " + std::to_string(i + 1) + " of '" + fn->name +
                "' is passed by reference (&) but parameter '" + param.name +
                "' is not a reference type. Remove '&' or change parameter to '" + param.type + "&'",
                call->line);
            exit(1);
        }
        if (arg_is_move && param.is_reference)
        {
            ErrorHandler::type_error(
                "Argument " + std::to_string(i + 1) + " of '" + fn->name +
                "' is passed by move (:) but parameter '" + param.name +
                "' is a reference. Use '&' for reference or remove ':'",
                call->line);
            exit(1);
        }

        std::string actual = infer_expression_type(arg.value.get(), scope);
        if (mentions_type_param(param.type, fn->type_params))
        {
            auto *lit = dynamic_cast<ArrayLiteral *>(arg.value.get());
            if (lit && actual.size() > 2 && actual.ends_with("[]"))
            {
                if (lit->element_type.empty()) lit->element_type = actual.substr(0, actual.size() - 2);
                lit->named = true;
            }
        }
        if (is_function_param || mentions_type_param(param.type, fn->type_params))
            continue;
        std::string expected = normalize_type(param.type);
        aim_repeat(arg.value.get(), expected);
        if (actual != "unknown" && !literal_fits(arg.value.get(), expected) &&
            !is_compatible_type(strip_module_prefix(actual), strip_module_prefix(expected)))
        {
            ErrorHandler::type_error(
                "Argument " + std::to_string(i + 1) + " of '" + fn->name + "' expects '" + expected +
                "' but got '" + actual + "'", call->line);
            exit(1);
        }
    }

    if (mentions_type_param(fn->return_type, fn->type_params))
        return "unknown";
    return fn->return_type.empty() ? "void" : normalize_type(fn->return_type);
}

// an inline function given to an array's indexOf, contains, remove, filter, count, any or all:
// it runs on each element, so its parameter is an element and its body must say true or false.
// sortBy and sortByDescending take one that gives each element its key: a number or a string.
// Returns the call's type
static std::string inline_function_type(LambdaExpr *lam, const std::string &method, const std::string &array_type, bool fixed,
                                        const std::map<std::string, std::string> &scope, int line)
{
    static const std::set<std::string> dynamic_only = {"remove", "filter", "sortBy", "sortByDescending"};
    static const std::set<std::string> takes = {"indexOf", "contains", "remove", "filter", "count", "any", "all", "sortBy", "sortByDescending"};
    if (!takes.count(method) || (fixed && dynamic_only.count(method)))
    {
        ErrorHandler::type_error("'" + method + "' on " + (fixed ? "a fixed-size array" : "an array") +
                                     " doesn't take an inline function (" +
                                     (fixed ? "indexOf, contains, count, any and all do)" : "indexOf, contains, remove, filter, count, any, all, sortBy and sortByDescending do)"),
                                 line);
        exit(1);
    }
    bool sorting = method == "sortBy" || method == "sortByDescending";
    std::string elem = fixed ? array_type.substr(0, array_type.rfind('[')) : array_type.substr(0, array_type.size() - 2);
    lam->placed = true;
    lam->param_type = elem;
    auto inner = scope;
    inner[lam->param] = elem;
    std::string said = normalize_type(infer_expression_type(lam->body.get(), inner));
    if (sorting)
    {
        static const std::set<std::string> keys = {"int", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float", "float32", "float64", "string", "unknown"};
        if (!keys.count(said))
        {
            ErrorHandler::type_error("The inline function given to '" + method + "' must give each element a number or a string to sort by; this one gives a '" +
                                         display_type_name(said) + "'", lam->line);
            exit(1);
        }
        return "void";
    }
    if (said != "bool" && said != "unknown")
    {
        ErrorHandler::type_error("The inline function given to '" + method + "' must say true or false for each element; this one is a '" +
                                     display_type_name(said) + "'", lam->line);
        exit(1);
    }
    if (method == "filter") return elem + "[]";
    if (method == "remove") return "void";
    if (method == "indexOf" || method == "count") return normalize_type("int");
    return "bool";
}

// { x = 1 } or {} as a declaration's value: the brace literal is of the declared type. A map
// or an array starts empty that way and takes no fields
static void type_brace_literal(Expression *init, const std::string &type, int line)
{
    auto *cc = dynamic_cast<ComponentConstruction *>(init);
    if (!cc || !cc->component_name.empty())
        return;
    if (type.ends_with("]") && !cc->args.empty())
    {
        ErrorHandler::type_error("'" + type + "' isn't a pod, so { ... } can't fill it: start it empty ({}) and add to it", line);
        exit(1);
    }
    cc->component_name = type;
}

// the component a construction names: the current module's first, then any
static const Component *find_component(const std::string &name)
{
    std::string flat = name;
    for (size_t pos; (pos = flat.find("::")) != std::string::npos;)
        flat.replace(pos, 2, "_");
    if (flat == name && !g_ctx_module.empty())
        if (auto it = g_components.find(g_ctx_module + "_" + name); it != g_components.end())
            return it->second;
    auto it = g_components.find(flat);
    return it == g_components.end() ? nullptr : it->second;
}

// Box(&list, title = "x") in code: positional args fill the props in order, named ones by name.
// A reference prop takes &value (written &items = list, or items = &list). Each arg's prop goes
// on the construction for the C++, which sets them by name
static void check_component_args(ComponentConstruction *cc, const Component &comp, const std::map<std::string, std::string> &scope)
{
    const auto &params = comp.params;
    auto names = [&] {
        std::string out;
        for (const auto &p : params) out += (out.empty() ? "" : ", ") + p->name;
        return out;
    };
    cc->props.clear();
    for (const auto &p : params) cc->props.push_back(p->name);
    cc->arg_props.assign(cc->args.size(), -1);
    std::set<int> given;
    for (size_t i = 0; i < cc->args.size(); i++)
    {
        auto &a = cc->args[i];
        if (auto *ref = dynamic_cast<ReferenceExpression *>(a.value.get()); ref && !a.name.empty())
        {
            a.value = std::move(ref->operand);
            a.is_reference = true;
        }
        int at = -1;
        if (!a.name.empty())
        {
            for (size_t k = 0; k < params.size(); k++)
                if (params[k]->name == a.name) at = (int)k;
            if (at < 0)
            {
                ErrorHandler::type_error("'" + comp.name + "' has no prop '" + a.name + "'" +
                                         (params.empty() ? "" : " (props: " + names() + ")"), cc->line);
                exit(1);
            }
        }
        else
        {
            if (i >= params.size())
            {
                ErrorHandler::type_error("'" + comp.name + "' takes " + std::to_string(params.size()) + " prop(s) but got " +
                                         std::to_string(cc->args.size()), cc->line);
                exit(1);
            }
            at = (int)i;
        }
        const ComponentParam &p = *params[at];
        if (!given.insert(at).second)
        {
            ErrorHandler::type_error("'" + comp.name + "' gets '" + p.name + "' twice", cc->line);
            exit(1);
        }
        if (!p.is_callback && p.is_reference && !a.is_reference)
        {
            ErrorHandler::type_error("'" + p.name + "' of '" + comp.name + "' is a reference: pass &" +
                                     (a.name.empty() ? "value" : a.name + " = value"), cc->line);
            exit(1);
        }
        if (!p.is_callback && !a.is_move)
        {
            std::string t = normalize_type(infer_expression_type(a.value.get(), scope));
            std::string want = normalize_type(p.type);
            aim_repeat(a.value.get(), want);
            if (t != "unknown" && !is_compatible_type(t, want) && !literal_fits(a.value.get(), want))
            {
                ErrorHandler::type_error("Prop '" + p.name + "' of '" + comp.name + "' is '" + want + "' but got '" + t + "'", cc->line);
                exit(1);
            }
        }
        cc->arg_props[i] = at;
    }
}

// a statement after which nothing runs: return, break, continue, or an if whose both sides are
static bool jumps_away(Statement *s)
{
    if (auto *ret = dynamic_cast<ReturnStatement *>(s))
        return !ret->is_yield;
    if (dynamic_cast<BreakStatement *>(s) || dynamic_cast<ContinueStatement *>(s))
        return true;
    if (auto *block = dynamic_cast<BlockStatement *>(s))
    {
        for (auto &inner : block->statements)
            if (jumps_away(inner.get()))
                return true;
        return false;
    }
    if (auto *if_stmt = dynamic_cast<IfStatement *>(s))
        return if_stmt->else_branch && jumps_away(if_stmt->then_branch.get()) && jumps_away(if_stmt->else_branch.get());
    return false;
}

std::string infer_expression_type(Expression *expr, const std::map<std::string, std::string> &scope)
{
    if (auto *lit = dynamic_cast<IntLiteral *>(expr))
    {
        if (lit->big)
            return "uint64";
        if (lit->value >= INT32_MIN && lit->value <= INT32_MAX)
            return "int32";
        return lit->value >= 0 && lit->value <= UINT32_MAX ? "uint32" : "int64";
    }
    if (dynamic_cast<FloatLiteral *>(expr))
        return "float64";  // float literals are 64-bit by default
    if (auto *str = dynamic_cast<StringLiteral *>(expr))
    {
        for (const auto &part : str->parse())
        {
            if (!part.expr)
                continue;
            std::string t = normalize_type(infer_expression_type(part.expr.get(), scope));
            static const std::set<std::string> printable_types = {
                "unknown", "string", "bool", "int8", "int16", "int32", "int64",
                "uint8", "uint16", "uint32", "uint64", "float32", "float64"};
            bool printable = printable_types.count(t) || is_enum_type(t);
            if (!printable)
            {
                ErrorHandler::type_error("'" + t + "' can't go in a string: ${" + part.content + "}");
                exit(1);
            }
        }
        return "string";
    }
    if (dynamic_cast<BoolLiteral *>(expr))
        return "bool";
    
    // Enum access type inference
    if (auto enum_access = dynamic_cast<EnumAccess *>(expr))
    {
        // Return the enum type name
        return enum_access->enum_name;
    }

    // Array literal type inference (dynamic array)
    if (auto arr = dynamic_cast<ArrayLiteral *>(expr))
    {
        if (arr->elements.empty())
            return "unknown[]";
        // Infer type from first element
        std::string elem_type = infer_expression_type(arr->elements[0].get(), scope);
        return elem_type + "[]";
    }

    // Array repeat literal type inference: [value; count] -> fixed-size array
    if (auto arr = dynamic_cast<ArrayRepeatLiteral *>(expr))
    {
        std::string elem_type = infer_expression_type(arr->value.get(), scope);
        // Get count as string - either int literal value or identifier name
        std::string count_str;
        if (auto int_lit = dynamic_cast<IntLiteral *>(arr->count.get())) {
            count_str = std::to_string(int_lit->value);
        } else if (auto id = dynamic_cast<Identifier *>(arr->count.get())) {
            count_str = id->name;
        } else {
            count_str = "?"; // Unknown - will be caught by type checker
        }
        return elem_type + "[" + count_str + "]";
    }

    // Index access type inference
    if (auto idx = dynamic_cast<IndexAccess *>(expr))
    {
        std::string arr_type = infer_expression_type(idx->array.get(), scope);
        // If it's a dynamic array type (e.g., int[]), return the element type
        if (arr_type.ends_with("[]"))
        {
            return arr_type.substr(0, arr_type.length() - 2);
        }
        // Check if it's a map type (e.g., int[string]), return the value type
        auto [value_type, key_type] = extract_map_types(arr_type);
        if (!value_type.empty())
        {
            return normalize_type(value_type);
        }
        // If it's a fixed-size array type (e.g., int[100]), return the element type
        size_t bracket_pos = arr_type.rfind('[');
        if (bracket_pos != std::string::npos && arr_type.back() == ']')
        {
            return arr_type.substr(0, bracket_pos);
        }
        return "unknown";
    }

    if (auto id = dynamic_cast<Identifier *>(expr))
    {
        if (scope.count(id->name))
            return scope.at(id->name);
        if (DefSchema::instance().is_handle(id->name))
            return id->name;
        return "unknown";
    }

    // Member access type inference (e.g., obj.field)
    if (auto member = dynamic_cast<MemberAccess *>(expr))
    {
        // First check if the object identifier exists in scope or is an enum type
        if (auto id = dynamic_cast<Identifier *>(member->object.get()))
        {
            // Data field token access: Type.field (used by Meta.has(Type.field))
            if (is_data_type(id->name) && has_data_field(id->name, member->member)) {
                return "field";
            }

            // If it's an enum type, this is valid (e.g., Color::Red)
            // Also valid if it's a type in DefSchema (e.g., Math.PI, System.log)
            if (!is_enum_type(id->name) &&
                !is_data_type(id->name) &&
                scope.find(id->name) == scope.end() &&
                DefSchema::instance().lookup_type(id->name) == nullptr)
            {
                ErrorHandler::type_error("Undefined variable '" + id->name + "' in member access", member->line);
                exit(1);
            }
            
            // Check if this is a shared constant or method access on a type
            if (auto type_def = DefSchema::instance().lookup_type(id->name))
            {
                // Look for a shared member with this name
                if (auto method = DefSchema::instance().lookup_method(id->name, member->member))
                {
                    if (method->is_shared && method->is_constant)
                    {
                        return normalize_type(method->return_type);
                    }
                }
                // not a variable, enum or pod: must be a member
                else if (scope.find(id->name) == scope.end() && !is_enum_type(id->name) && !is_data_type(id->name))
                {
                    std::string known;
                    for (const auto &m : type_def->methods)
                        if (m.is_shared && m.is_constant)
                            known += (known.empty() ? "" : ", ") + m.name;
                    ErrorHandler::type_error(
                        "'" + id->name + "' has no constant '" + member->member + "'" +
                        (known.empty() ? "" : " (available: " + known + ")"), member->line);
                    exit(1);
                }
            }
        }
        
        std::string obj_type = infer_expression_type(member->object.get(), scope);
        if (obj_type == "unknown")
            return "unknown";

        // Check if object type is a known data type and look up the field type
        if (is_data_type(obj_type))
        {
            std::string field_type = get_data_field_type(obj_type, member->member);
            if (!field_type.empty())
            {
                return normalize_type(field_type);
            }
            require_data_field(obj_type, member->member, member->line);
        }

        // a component's pub field or parameter: what it was declared as
        if (const Component *comp = find_component(obj_type))
        {
            for (const auto &v : comp->state)
                if (v->is_public && v->name == member->member) return normalize_type(v->type);
            for (const auto &p : comp->params)
                if (p->is_public && !p->is_callback && p->name == member->member) return normalize_type(p->type);
        }

        // Check if it's a schema type with known fields/properties
        // For now, return unknown - could be extended to check schema for field types
        return "unknown";
    }

    // Reference expression type inference (&expr) - returns type of operand
    if (auto ref_expr = dynamic_cast<ReferenceExpression *>(expr))
    {
        return infer_expression_type(ref_expr->operand.get(), scope);
    }

    // Move expression type inference (:expr) - returns type of operand
    if (auto move_expr = dynamic_cast<MoveExpression *>(expr))
    {
        return infer_expression_type(move_expr->operand.get(), scope);
    }

    // Unary operator type inference (e.g., -x, !x)
    if (auto unary = dynamic_cast<UnaryOp *>(expr))
    {
        std::string operand_type = infer_expression_type(unary->operand.get(), scope);
        if (unary->op == "!")
        {
            return "bool";
        }
        // Unary +/- only makes sense on numeric types
        if (unary->op == "-" || unary->op == "+")
        {
            static const std::set<std::string> numeric = {
                "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float32", "float64"};
            if (numeric.count(operand_type))
            {
                return operand_type == "uint32" ? "int64" : operand_type;
            }
            if (operand_type != "unknown")
            {
                ErrorHandler::type_error("Unary '" + unary->op + "' operator requires numeric type, got '" + operand_type + "'", unary->line);
                exit(1);
            }
            return "unknown";
        }
        return "unknown";
    }

    // Postfix operator type inference (e.g., i++, i--)
    if (auto postfix = dynamic_cast<PostfixOp *>(expr))
    {
        return infer_expression_type(postfix->operand.get(), scope);
    }

    // Ternary operator type inference (cond ? true_expr : false_expr)
    if (auto ternary = dynamic_cast<TernaryOp *>(expr))
    {
        // the condition is typed too: a method call in it needs its receiver's type for codegen
        infer_expression_type(ternary->condition.get(), scope);
        // The result type is the type of the true/false branches (they should match)
        std::string true_type = infer_expression_type(ternary->true_expr.get(), scope);
        std::string false_type = infer_expression_type(ternary->false_expr.get(), scope);
        
        // a brace list can't be a ?: branch in C++: give array literals their type
        std::string array_type = true_type.ends_with("[]") && !true_type.starts_with("unknown") ? true_type
                               : false_type.ends_with("[]") && !false_type.starts_with("unknown") ? false_type : "";
        if (!array_type.empty())
            for (Expression *side : {ternary->true_expr.get(), ternary->false_expr.get()})
                if (auto *lit = dynamic_cast<ArrayLiteral *>(side); lit && lit->element_type.empty())
                    lit->propagate_element_type(array_type.substr(0, array_type.size() - 2));

        // If one side is unknown, return the other
        if (true_type == "unknown") return false_type;
        if (false_type == "unknown") return true_type;
        
        // Both sides should have compatible types
        if (!is_compatible_type(true_type, false_type) && !is_compatible_type(false_type, true_type))
        {
            ErrorHandler::type_error("Ternary operator branches have incompatible types '" + true_type + "' and '" + false_type + "'", -1);
            exit(1);
        }
        
        return true_type;
    }

    // Match expression type inference - all arms must have compatible types
        // an inline function reaches here only when no array method took it
    if (auto lam = dynamic_cast<LambdaExpr *>(expr))
    {
        if (!lam->placed)
        {
            ErrorHandler::type_error("An inline function (" + lam->param + " => ...) only goes to an array's indexOf, contains, remove, "
                                     "filter, count, any or all. Anywhere else, make it a method and pass &name", lam->line);
            exit(1);
        }
        return "inline-function";
    }
    if (auto match = dynamic_cast<MatchExpr *>(expr))
    {
        if (match->arms.empty())
        {
            return "unknown";
        }
        
        std::string result_type = "unknown";
        for (const auto& arm : match->arms)
        {
            auto arm_scope = scope;
            for (const auto &binding : arm.pattern.variant_bindings)
                arm_scope[binding.name] = binding.type;
            for (const auto &field : arm.pattern.fields)
                if (!field.value)
                    arm_scope[field.name] = get_data_field_type(arm.pattern.type_name, field.name);
            std::string arm_type = infer_expression_type(arm.body.get(), arm_scope);
            if (arm_type == "unknown") continue;
            
            if (result_type == "unknown")
            {
                result_type = arm_type;
            }
            else if (!is_compatible_type(arm_type, result_type) && !is_compatible_type(result_type, arm_type))
            {
                if (arm_type == "void" || result_type == "void")
                {
                    ErrorHandler::type_error(
                        "Match expression mixes value and non-value arms. "
                        "Use 'yield <expr>;' inside block arms when the match result is used",
                        arm.line);
                    exit(1);
                }
                ErrorHandler::type_error("Match arm has incompatible type '" + arm_type + 
                    "' (expected '" + result_type + "')", arm.line);
                exit(1);
            }
        }
        
        if (result_type != "unknown" && result_type != "void")
            match->result_type = result_type;
        return result_type;
    }

    // Block expression type inference: only a yield gives a block a value, the first one, as the
    // arm ends there. A last expression statement is just a statement, as in the generated code:
    // a call that returns something there doesn't make the block a value. An arm that returns,
    // breaks or continues before it yields has no value of its own (unknown, the other arms decide)
    if (auto block = dynamic_cast<BlockExpr *>(expr))
    {
        for (const auto &s : block->statements)
        {
            auto *ret_stmt = dynamic_cast<ReturnStatement *>(s.get());
            if (ret_stmt && ret_stmt->is_yield)
                return ret_stmt->value ? infer_expression_type(ret_stmt->value.get(), scope) : "void";
            if (jumps_away(s.get()))
                return "unknown";
        }
        return "void";
    }

    if (auto *cc = dynamic_cast<ComponentConstruction *>(expr))
    {
        const std::string &name = cc->component_name;
        bool known_pod = g_data_type_field_types.count(pod_key(name)) > 0;
        for (auto &a : cc->args)
        {
            std::string t = normalize_type(infer_expression_type(a.value.get(), scope));
            if (!known_pod || a.name.empty())
                continue;
            std::string field_type = get_data_field_type(name, a.name);
            if (field_type.empty())
            {
                ErrorHandler::type_error("'" + name + "' has no field '" + a.name + "'", cc->line);
                exit(1);
            }
            aim_repeat(a.value.get(), normalize_type(field_type));
            if (t != "unknown" && !is_compatible_type(t, normalize_type(field_type)) && !literal_fits(a.value.get(), field_type))
            {
                ErrorHandler::type_error("Field '" + a.name + "' of '" + name + "' is '" + normalize_type(field_type) +
                                         "' but got '" + t + "'", cc->line);
                exit(1);
            }
        }
        if (!known_pod)
            if (const Component *comp = find_component(name))
                check_component_args(cc, *comp, scope);
        if (name.ends_with("]"))
            return normalize_type(name);
        return name.empty() ? "unknown" : name;
    }

    if (auto *mc = dynamic_cast<MethodCall *>(expr))
    {
        std::string t = normalize_type(infer_expression_type(mc->receiver.get(), scope));
        mc->receiver_type = t;
        // ["a", "b"].contains(x): the brace list needs its type in C++
        if (auto *arr = dynamic_cast<ArrayLiteral *>(mc->receiver.get()); arr && t.ends_with("[]"))
            arr->element_type = t.substr(0, t.size() - 2);
        LambdaExpr *lam = mc->args.size() == 1 ? dynamic_cast<LambdaExpr *>(mc->args[0].value.get()) : nullptr;
        if (lam && t.ends_with("[]"))
            return inline_function_type(lam, mc->method, t, false, scope, mc->line);
        // a map has no element order to search with an inline function: its keys are walked
        if (lam && !extract_map_types(t).first.empty())
        {
            ErrorHandler::type_error("A map has no '" + mc->method + "' that takes an inline function; go through its keys with 'for k in map'",
                                     mc->line);
            exit(1);
        }
        for (auto &a : mc->args)
            infer_expression_type(a.value.get(), scope);
        if (t == "unknown")
            return "unknown";
        std::string arr = DefSchema::array_def(t);
        std::string def_t = arr.empty() ? t : arr;
        if (arr.empty() && !DefSchema::instance().lookup_type(def_t))
            return "unknown";  // component or pod receiver, C++ resolves it
        const auto *m = DefSchema::instance().lookup_method(def_t, mc->method, mc->args.size());
        if (!m || m->is_shared)
        {
            ErrorHandler::type_error("'" + t + "' has no method '" + mc->method + "' with " +
                                     std::to_string(mc->args.size()) + " argument(s)", mc->line);
            exit(1);
        }
        if (!arr.empty())
            return array_method_type(m->return_type, t);
        return m->return_type.empty() ? "void" : normalize_type(m->return_type);
    }

    if (auto func = dynamic_cast<FunctionCall *>(expr))
    {
        if (func->name == "Json.stringify" && func->args.size() == 1)
        {
            std::string t = normalize_type(infer_expression_type(func->args[0].value.get(), scope));
            if (auto *arr = dynamic_cast<ArrayLiteral *>(func->args[0].value.get()); arr && t.ends_with("[]"))
                arr->element_type = t.substr(0, t.size() - 2);
            if (!is_json_type(t))
            {
                ErrorHandler::type_error("Json.stringify can't write a '" + t + "'", func->line);
                exit(1);
            }
            return "string";
        }
        // expect(condition): a test's check
        if (func->name == "expect" && !scope.count("expect"))
        {
            if (!g_ctx_test)
            {
                ErrorHandler::type_error("expect only works inside a test block: test \"what it checks\" { expect(...); }", func->line);
                exit(1);
            }
            if (func->args.size() != 1 || !func->args[0].name.empty())
            {
                ErrorHandler::type_error("expect takes one argument, the condition: expect(a == b)", func->line);
                exit(1);
            }
            std::string t = infer_expression_type(func->args[0].value.get(), scope);
            if (t != "unknown" && normalize_type(t) != "bool")
            {
                ErrorHandler::type_error("expect wants a bool, not a '" + display_type_name(normalize_type(t)) + "': expect(" +
                                         (func->source_text.empty() ? "..." : func->source_text) + " == ...)", func->line);
                exit(1);
            }
            return "void";
        }
        // mount(Counter(start = 2)): a component on a test's page
        if (func->name == "mount" && !scope.count("mount") && !resolve_free_function("mount", scope, func->line))
        {
            if (!g_ctx_test)
            {
                ErrorHandler::type_error("mount only works inside a test block: test \"what it checks\" { Mounted m = mount(Counter()); }", func->line);
                exit(1);
            }
            auto *cc = func->args.size() == 1 && func->args[0].name.empty() ? dynamic_cast<ComponentConstruction *>(func->args[0].value.get()) : nullptr;
            if (!cc || !is_component_name(cc->component_name))
            {
                ErrorHandler::type_error("mount takes a component, built in place: mount(Counter()) or mount(Counter(start = 2))", func->line);
                exit(1);
            }
            infer_expression_type(cc, scope);
            return "Mounted";
        }
        if (const FunctionDef *free_fn = resolve_free_function(func->name, scope, func->line))
        {
            return check_free_function_call(free_fn, func, scope);
        }

        std::string full_name = func->name;
        std::string obj_name;
        std::string method_name = full_name;

        size_t dot_pos = full_name.rfind('.');
        
        // Handle EnumName.size() - returns int32
        if (dot_pos != std::string::npos)
        {
            std::string potential_enum = full_name.substr(0, dot_pos);
            std::string method = full_name.substr(dot_pos + 1);
            if (method == "size" && is_enum_type(potential_enum))
            {
                return "int32";
            }
        }
        if (dot_pos != std::string::npos)
        {
            obj_name = full_name.substr(0, dot_pos);
            method_name = full_name.substr(dot_pos + 1);
            
            // Only validate simple identifiers (not complex expressions like array access)
            // Complex expressions like balls[i] contain brackets, so skip those
            bool is_simple_identifier = (obj_name.find('[') == std::string::npos) && 
                                       (obj_name.find('(') == std::string::npos);
            
            // `r.servers.size()` on a local pod: the variable to look up is `r`
            std::string obj_base = obj_name.substr(0, obj_name.find('.'));
            if (is_simple_identifier && scope.count(obj_name))
                func->receiver_type = scope.at(obj_name);
            if (is_simple_identifier && !obj_name.empty() && scope.find(obj_base) == scope.end())
            {
                // Check if it's a handle type or enum - those are validated by schema lookup below
                bool is_handle = DefSchema::instance().is_handle(obj_name);
                bool is_enum = is_enum_type(obj_name);
                
                // Check if obj_name is a valid type with a namespace mapping (e.g., DOMElement -> dom, System -> system)
                // Also walk the inheritance chain (e.g., Canvas -> DOMElement means check canvas:: then dom::)
                std::string snake_method = DefSchema::to_snake_case(method_name);
                // Image.fromBlob: shared method on the type itself
                const MethodDef *own = DefSchema::instance().lookup_method(obj_name, method_name);
                bool is_valid_schema_call = own && own->is_shared;
                
                std::string current_type = obj_name;
                while (!current_type.empty() && !is_valid_schema_call) {
                    std::string type_ns = DefSchema::instance().get_namespace_for_type(current_type);
                    if (!type_ns.empty()) {
                        const auto *entry = DefSchema::instance().lookup_func(snake_method);
                        if (entry && entry->ns == type_ns) {
                            // Found method in this namespace - but is it callable statically?
                            // Instance methods have a handle as first param and can't be called on the type name
                            bool is_instance_method = !entry->method->params.empty() && 
                                                      DefSchema::instance().is_handle(entry->method->params[0].type);
                            
                            if (is_instance_method) {
                                // Instance method called statically - error with helpful message
                                ErrorHandler::type_error(
                                    "'" + method_name + "' is an instance method on '" + entry->method->params[0].type +
                                    "' and cannot be called on '" + obj_name + "'. Use instance." + method_name + "(...) instead",
                                    func->line);
                                exit(1);
                            }
                            is_valid_schema_call = true;
                            break;
                        }
                    }
                    // Walk up inheritance chain (e.g., Canvas -> DOMElement)
                    std::string parent_type;
                    auto* type_def = DefSchema::instance().lookup_type(current_type);
                    if (type_def && !type_def->extends.empty()) {
                        parent_type = type_def->extends;
                    }
                    current_type = parent_type;
                }
                
                // Check if obj_name is a static utility type (e.g., Math, Json)
                auto* static_method = DefSchema::instance().lookup_method(obj_name, method_name);
                bool has_static_method = static_method && static_method->is_shared;
                
                // If not in scope and not a handle/enum/schema-namespace/static-method-type, it's undefined
                if (!is_handle && !is_enum && !is_valid_schema_call && !has_static_method)
                {
                    ErrorHandler::type_error("Undefined variable '" + obj_name + "' in method call", func->line);
                    exit(1);
                }
                if (is_handle && !is_valid_schema_call && !has_static_method &&
                    !DefSchema::instance().lookup_method(obj_name, method_name))
                {
                    std::string known;
                    std::set<std::string> seen;
                    for (std::string t = obj_name; !t.empty();)
                    {
                        const TypeDef *td = DefSchema::instance().lookup_type(t);
                        if (!td) break;
                        for (const auto &m : td->methods)
                            if (m.is_shared && !m.is_constant && seen.insert(m.name).second)
                                known += (known.empty() ? "" : ", ") + m.name;
                        t = td->extends;
                    }
                    ErrorHandler::type_error("'" + obj_name + "' has no static method '" + method_name + "'" +
                                             (known.empty() ? "" : " (available: " + known + ")"), func->line);
                    exit(1);
                }
            }
        }

                // Handle array/vector/string methods BEFORE schema lookup
        // These are built-in methods that shouldn't be confused with schema functions.
        // page.blocks.indexOf(...): a path of pod fields is typed like a variable
        std::string path_type = !obj_name.empty() && !scope.count(obj_name) && obj_name.find('[') == std::string::npos &&
                                        obj_name.find('(') == std::string::npos
                                    ? member_path_type(obj_name, scope)
                                    : "";
        if (!path_type.empty() && (path_type.ends_with("]") || path_type == "string"))
            func->receiver_type = path_type;
        else
        {
            // a.count.toInt64(): a number field's own methods need its type too
            if (!path_type.empty() && !DefSchema::instance().is_handle(path_type) && DefSchema::instance().lookup_type(path_type))
                func->receiver_type = path_type;
            path_type.clear();
        }
        if (!obj_name.empty() && (scope.count(obj_name) || !path_type.empty()))
        {
            std::string obj_type = scope.count(obj_name) ? scope.at(obj_name) : path_type;
            
            // Check if it's any array type (dynamic [] or fixed-size [N])
            bool is_dynamic_array = obj_type.ends_with("[]");
            bool is_fixed_array = false;
            if (!is_dynamic_array) {
                size_t bracket_pos = obj_type.rfind('[');
                if (bracket_pos != std::string::npos && obj_type.back() == ']') {
                    std::string size_str = obj_type.substr(bracket_pos + 1, obj_type.length() - bracket_pos - 2);
                    is_fixed_array = !size_str.empty() && std::all_of(size_str.begin(), size_str.end(), ::isdigit);
                }
            }
            
            // only methods declared in the core defs
            auto builtin_method_error = [&](const std::string &kind) {
                const TypeDef *td = DefSchema::instance().lookup_type(kind);
                std::set<std::string> names;
                if (td)
                    for (const auto &m : td->methods)
                        if (!m.is_shared)
                            names.insert(m.name);
                std::string list;
                for (const auto &n : names)
                    list += (list.empty() ? "" : ", ") + n;
                std::string what = kind == "array" ? "An array" : kind == "fixed_array" ? "A fixed-size array" : "A string";
                if (!names.count(method_name))
                    ErrorHandler::type_error(what + " has no method '" + method_name + "' (available: " + list + ")", func->line);
                else
                    ErrorHandler::type_error("'" + method_name + "' on " + (kind == "array" ? "an array" : kind == "fixed_array" ? "a fixed-size array" : "a string") +
                                             " doesn't take " + std::to_string(func->args.size()) + " argument(s)", func->line);
                exit(1);
            };

            // an inline function: typed against the array's element, see inline_function_type
            LambdaExpr *lam = func->args.size() == 1 ? dynamic_cast<LambdaExpr *>(func->args[0].value.get()) : nullptr;
            if (lam && (is_dynamic_array || is_fixed_array))
                return inline_function_type(lam, method_name, obj_type, is_fixed_array, scope, func->line);
            if (lam && !extract_map_types(normalize_type(obj_type)).first.empty())
            {
                ErrorHandler::type_error("A map has no '" + method_name + "' that takes an inline function; go through its keys with 'for k in map'",
                                         func->line);
                exit(1);
            }
            // the arguments are typed here too: xs.push(cs[k].getContext2d()) returns before the
            // schema walk below, and the inner call needs its receiver type for codegen
            if (is_dynamic_array || is_fixed_array || normalize_type(obj_type) == "string")
                for (auto &a : func->args)
                    infer_expression_type(a.value.get(), scope);

            // Use DefSchema for array method lookups
            if (is_dynamic_array || is_fixed_array)
            {
                std::string kind = is_fixed_array ? "fixed_array" : "array";
                if (auto* method_def = DefSchema::instance().lookup_method(kind, method_name, func->args.size()))
                    return array_method_type(method_def->return_type, obj_type);
                builtin_method_error(kind);
            }
            
            // Use DefSchema for string method lookups
            if (normalize_type(obj_type) == "string")
            {
                if (auto* method_def = DefSchema::instance().lookup_method("string", method_name)) {
                    if (method_def->params.size() == func->args.size() ||
                        // Handle overloaded methods like substr(start) and substr(start, len)
                        (method_name == "subStr" && (func->args.size() == 1 || func->args.size() == 2))) {
                        return method_def->return_type.empty() ? "void" : normalize_type(method_def->return_type);
                    }
                }
                if (auto *m = DefSchema::instance().lookup_method("string", method_name, func->args.size()))
                    return m->return_type.empty() ? "void" : normalize_type(m->return_type);
                builtin_method_error("string");
            }

            // Use DefSchema for other builtin-type instance methods
            // (e.g. float.toInt(), int.toString(), bool.toString())
            if (auto* method_def = DefSchema::instance().lookup_method(normalize_type(obj_type), method_name, func->args.size())) {
                if (method_def->mapping_type == MappingType::Inline && !method_def->is_shared) {
                    return method_def->return_type.empty() ? "void" : normalize_type(method_def->return_type);
                }
            }
            // a number or bool has only what its def declares; anything else would reach C++ as a member call
            static const std::set<std::string> primitives = {"bool", "int8", "int16", "int32", "int64",
                "uint8", "uint16", "uint32", "uint64", "float32", "float64"};
            if (std::string pt = normalize_type(obj_type); primitives.count(pt))
            {
                std::set<std::string> names;
                if (const TypeDef *td = DefSchema::instance().lookup_type(pt))
                    for (const auto &m : td->methods)
                        if (!m.is_shared)
                            names.insert(m.name);
                std::string list;
                for (const auto &n : names)
                    list += (list.empty() ? "" : ", ") + n;
                ErrorHandler::type_error("'" + pt + "' has no method '" + method_name + "' with " +
                                         std::to_string(func->args.size()) + " argument(s)" +
                                         (list.empty() ? "" : " (available: " + list + ")"), func->line);
                exit(1);
            }
        }

        // handle.onEvent(&handler)
        if (!obj_name.empty() && scope.count(obj_name))
        {
            std::string obj_type = normalize_type(scope.at(obj_name));
            if (DefSchema::instance().is_handle(obj_type))
            {
                if (auto *ev = DefSchema::instance().lookup_method(obj_type, method_name))
                {
                    if (ev->mapping_type == MappingType::Event)
                    {
                        if (func->args.size() != 1 || ev->params.empty())
                        {
                            ErrorHandler::type_error("'" + full_name + "' takes exactly one '&handler' argument", func->line);
                            exit(1);
                        }
                        std::string err = check_schema_callback(func->args[0], ev->params[0], full_name, method_name,
                                                                SchemaEventSpec::parse(ev->mapping_value).pod);
                        if (!err.empty())
                        {
                            ErrorHandler::type_error(err, func->line);
                            exit(1);
                        }
                        return "void";
                    }
                }
            }
        }

        // own method wins over a platform function; its arguments are typed like any other
        // expression (a method call inside one needs its receiver's type for codegen)
        if (obj_name.empty() && g_ctx_component)
        {
            for (const auto &m : g_ctx_component->methods)
                if (m.name == method_name)
                {
                    for (auto &a : func->args)
                        infer_expression_type(a.value.get(), scope);
                    return m.return_type.empty() ? "void" : normalize_type(m.return_type);
                }
        }

        // Clipboard.onPasteText(&h)
        if (!obj_name.empty() && !scope.count(obj_name))
        {
            if (const MethodDef *ev = DefSchema::instance().lookup_method(obj_name, method_name);
                ev && ev->mapping_type == MappingType::Event && ev->is_shared)
            {
                if (func->args.size() != 1 || ev->params.empty())
                {
                    ErrorHandler::type_error("'" + full_name + "' takes exactly one '&handler' argument", func->line);
                    exit(1);
                }
                std::string err = check_schema_callback(func->args[0], ev->params[0], full_name, method_name,
                                                        SchemaEventSpec::parse(ev->mapping_value).pod);
                if (!err.empty())
                {
                    ErrorHandler::type_error(err, func->line);
                    exit(1);
                }
                return "void";
            }
        }

        // receiver's own type first, open/close/free exist in several namespaces
        std::string snake_method = DefSchema::to_snake_case(method_name);
        const DefSchema::FuncLookupResult *entry = nullptr;
        DefSchema::FuncLookupResult typed_entry;
        bool own_method = false;  // Math.log is Math's, not system::log
        if (!obj_name.empty())
        {
            std::string owner = scope.count(obj_name) ? normalize_type(scope.at(obj_name)) : obj_name;
            if (DefSchema::instance().lookup_type(owner))
            {
                const MethodDef *md = DefSchema::instance().lookup_method(owner, method_name);
                if (md && md->mapping_type == MappingType::Map && md->mapping_value.find("::") != std::string::npos)
                {
                    typed_entry.ns = md->mapping_value.substr(0, md->mapping_value.find("::"));
                    typed_entry.type_name = owner;
                    typed_entry.method = md;
                    entry = &typed_entry;
                }
                else if (md)
                    own_method = true;
                // a value of a browser type: the method is its own or doesn't exist, never one
                // of another type that happens to share the name
                else if (scope.count(obj_name) && DefSchema::instance().is_handle(owner))
                {
                    ErrorHandler::type_error("'" + owner + "' has no method '" + method_name + "'", func->line);
                    exit(1);
                }
            }
        }
        if (!entry && !own_method)
            entry = DefSchema::instance().lookup_func(snake_method);

        if (entry)
        {
            size_t expected_args = entry->method->params.size();
            size_t actual_args = func->args.size();
            size_t param_offset = 0;

            bool implicit_obj = false;
            // found on the receiver's own type: the def's params come after the receiver
            bool on_own_type = entry == &typed_entry && scope.count(obj_name);
            if (!obj_name.empty() && !on_own_type)
            {
                if (scope.count(obj_name))
                {
                    // Only treat as implicit object if function actually expects a handle as first arg
                    if (!entry->method->params.empty())
                    {
                        std::string first_param_type = entry->method->params[0].type;
                        if (DefSchema::instance().is_handle(first_param_type))
                        {
                            std::string obj_type = scope.at(obj_name);
                            if (is_compatible_type(obj_type, first_param_type))
                            {
                                implicit_obj = true;
                            }
                        }
                    }
                    // If obj is in scope but types don't match, skip schema validation.
                    // This handles component method calls that happen to share names with schema methods.
                    if (!implicit_obj)
                    {
                        return "unknown";
                    }
                }
                else if (obj_name.find_first_of(".[") != std::string::npos && scope.count(obj_name.substr(0, obj_name.find_first_of(".["))))
                {
                    // a value (a.b, a[i].b), not a type name
                    return "unknown";
                }
                else
                {
                    // obj_name is NOT in scope - it's a type name or namespace
                    // Check if this is a valid static call
                    
                    bool is_valid_call = false;
                    
                    // Check if obj_name is a known handle type
                    bool is_handle_type = DefSchema::instance().is_handle(obj_name);
                    
                    if (entry->method->is_shared && entry->type_name == obj_name)
                    {
                        // Image.fromBlob(blob)
                        is_valid_call = true;
                    }
                    else if (!entry->method->params.empty() && DefSchema::instance().is_handle(entry->method->params[0].type))
                    {
                        // Method expects a handle as first param (instance method)
                        // Only allow if obj_name matches the expected handle type
                        if (is_handle_type && is_compatible_type(obj_name, entry->method->params[0].type))
                        {
                            // Valid: DOMElement.createElement() where first param is DOMElement
                            is_valid_call = true;
                        }
                        else
                        {
                            // Invalid: trying to call instance method statically with wrong type
                            ErrorHandler::type_error(
                                "'" + method_name + "' is an instance method on '" + entry->method->params[0].type +
                                "' and cannot be called on '" + obj_name + "'. Use instance." + method_name + "(...) instead",
                                func->line);
                            exit(1);
                        }
                    }
                    else
                    {
                        // True static method (no handle as first param)
                        // Two valid cases:
                        // 1. Called via namespace: namespace.method() where obj_name matches entry->ns
                        // 2. Called via handle type: HandleType.method() where return type matches handle type
                        //    This supports "shared def" pattern (static factory methods)
                        std::string expected_ns = obj_name;
                        std::transform(expected_ns.begin(), expected_ns.end(), expected_ns.begin(), ::tolower);
                        
                        if (entry->ns == expected_ns)
                        {
                            // Case 1: namespace.method()
                            is_valid_call = true;
                        }
                        else if (is_handle_type && !entry->method->return_type.empty() && 
                                 is_compatible_type(entry->method->return_type, obj_name))
                        {
                            // Case 2: HandleType.method() where method returns that handle type
                            // This is a "shared def" / static factory method pattern
                            is_valid_call = true;
                        }
                        else
                        {
                            ErrorHandler::type_error(
                                "Method '" + method_name + "' does not belong to '" + obj_name +
                                "'. It belongs to the '" + entry->ns + "' namespace",
                                func->line);
                            exit(1);
                        }
                    }
                }
            }

            if (implicit_obj)
            {
                param_offset = 1;
            }

            // values fill params in order, callbacks match by name or order
            const auto &params = entry->method->params;
            auto is_callback = [](const MethodParam &p) { return p.type.rfind("def", 0) == 0; };
            size_t value_params = 0, required_values = 0;
            for (size_t i = param_offset; i < params.size(); i++)
            {
                if (is_callback(params[i])) continue;
                value_params++;
                if (!params[i].has_default) required_values++;
            }
            std::vector<const MethodParam *> callback_params;
            for (size_t i = param_offset; i < params.size(); i++)
                if (is_callback(params[i])) callback_params.push_back(&params[i]);

            size_t value_index = 0, next_callback = 0;
            std::set<const MethodParam *> bound;
            for (size_t i = 0; i < actual_args; ++i)
            {
                const auto &arg = func->args[i];
                if (!arg.is_reference && arg.name.empty())
                {
                    if (value_index >= value_params)
                    {
                        ErrorHandler::type_error(
                            "Function '" + full_name + "' takes " + std::to_string(value_params) +
                            " value argument(s) but got more", func->line);
                        exit(1);
                    }
                    // the value_index-th non-callback param
                    size_t pi = param_offset, seen = 0;
                    while (pi < params.size() && (is_callback(params[pi]) || seen++ != value_index)) pi++;
                    std::string arg_type = infer_expression_type(arg.value.get(), scope);
                    std::string expected_type = normalize_type(params[pi].type); // Mods -> uint8
                    aim_repeat(arg.value.get(), expected_type);
                    if (!is_compatible_type(arg_type, expected_type) && !literal_fits(arg.value.get(), expected_type))
                    {
                        ErrorHandler::type_error(
                            "Argument " + std::to_string(i + 1) + " of '" + full_name + "' expects '" + expected_type +
                            "' but got '" + arg_type + "'",
                            func->line);
                        exit(1);
                    }
                    value_index++;
                    continue;
                }
                const MethodParam *param = nullptr;
                if (!arg.name.empty())
                {
                    for (const auto *p : callback_params)
                        if (p->name == arg.name) param = p;
                    if (!param)
                    {
                        std::string names;
                        for (const auto *p : callback_params) names += (names.empty() ? "" : ", ") + p->name;
                        ErrorHandler::type_error(
                            "'" + full_name + "' has no callback named '" + arg.name + "'" +
                            (names.empty() ? "" : " (available: " + names + ")"), func->line);
                        exit(1);
                    }
                }
                else
                {
                    while (next_callback < callback_params.size() && bound.count(callback_params[next_callback])) next_callback++;
                    if (next_callback >= callback_params.size())
                    {
                        ErrorHandler::type_error("'" + full_name + "' got more callback arguments than it has events", func->line);
                        exit(1);
                    }
                    param = callback_params[next_callback++];
                }
                bound.insert(param);
                std::string pod;
                if (const MethodDef *ev = DefSchema::instance().lookup_method(normalize_type(entry->method->return_type), param->name))
                    if (ev->mapping_type == MappingType::Event)
                        pod = SchemaEventSpec::parse(ev->mapping_value).pod;
                std::string err = check_schema_callback(arg, *param, full_name, param->name, pod);
                if (!err.empty())
                {
                    ErrorHandler::type_error(err, func->line);
                    exit(1);
                }
            }
            if (value_index < required_values)
            {
                ErrorHandler::type_error(
                    "Function '" + full_name + "' expects at least " + std::to_string(required_values) +
                    " argument(s) but got " + std::to_string(value_index),
                    func->line);
                exit(1);
            }

            return entry->method->return_type.empty() ? "void" : entry->method->return_type;
        }
        else
        {
            // a shared def of the type itself, Math.round(x): its return type, so a method
            // chained on the result (Math.round(x).toInt64()) knows what it's called on
            if (own_method && !scope.count(obj_name))
            {
                const MethodDef *md = DefSchema::instance().lookup_method(obj_name, method_name);
                if (md && md->is_shared)
                {
                    std::vector<std::string> arg_types;
                    for (auto &a : func->args)
                        arg_types.push_back(normalize_type(infer_expression_type(a.value.get(), scope)));
                    // overloaded by type (Math.min on ints): the one every argument is exactly, a
                    // literal counting as any type it fits; else the first, as before
                    if (const TypeDef *td = DefSchema::instance().lookup_type(obj_name))
                        for (const auto &m : td->methods)
                        {
                            if (m.name != method_name || !m.is_shared || m.params.size() != func->args.size())
                                continue;
                            bool exact = true;
                            for (size_t i = 0; i < m.params.size() && exact; i++)
                            {
                                std::string want = normalize_type(m.params[i].type);
                                Expression *arg = func->args[i].value.get();
                                if (auto *u = dynamic_cast<UnaryOp *>(arg); u && u->op == "-")
                                    arg = u->operand.get();
                                exact = arg_types[i] == want || (dynamic_cast<IntLiteral *>(arg) && want != "float32" &&
                                                                 want != "float64" && literal_fits(func->args[i].value.get(), want));
                            }
                            if (exact)
                            {
                                if (&m != DefSchema::instance().lookup_method(obj_name, method_name, func->args.size()))
                                    func->def_overload = &m;
                                md = &m;
                                break;
                            }
                        }
                    return md->return_type.empty() ? "void" : normalize_type(md->return_type);
                }
            }
            if (!obj_name.empty() && scope.count(obj_name))
            {
                std::string type = scope.at(obj_name);
                if (DefSchema::instance().is_handle(type))
                {
                    ErrorHandler::type_error(
                        "Method '" + method_name + "' not found for type '" + type + "'",
                        func->line);
                    exit(1);
                }
            }
        }
        return "unknown";
    }

    if (auto bin = dynamic_cast<BinaryOp *>(expr))
    {
        std::string op = bin->op;
        std::string l = infer_expression_type(bin->left.get(), scope);
        std::string r = infer_expression_type(bin->right.get(), scope);

        // Comparison operators return bool
        if (op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=")
        {
            // xs == ["a", "b"]: the literal takes the array's type, so it is a value to compare with
            if (op == "==" || op == "!=")
            {
                std::string array_type = l.ends_with("[]") && !l.starts_with("unknown") ? l
                                       : r.ends_with("[]") && !r.starts_with("unknown") ? r : "";
                if (!array_type.empty())
                    for (Expression *side : {bin->left.get(), bin->right.get()})
                        if (auto *lit = dynamic_cast<ArrayLiteral *>(side); lit && lit->element_type.empty())
                            lit->propagate_element_type(array_type.substr(0, array_type.size() - 2));
            }
            // different enums can share values
            std::string ln = normalize_type(l), rn = normalize_type(r);
            if (is_enum_type(ln) && is_enum_type(rn))
            {
                auto base = [](const std::string &t) { size_t d = t.rfind('.'); return d == std::string::npos ? t : t.substr(d + 1); };
                if (base(ln) != base(rn))
                {
                    ErrorHandler::type_error("Comparing a '" + l + "' with a '" + r + "': values of different enums are never equal in meaning", 0);
                    exit(1);
                }
            }
            return "bool";
        }
        // Logical operators return bool
        if (op == "&&" || op == "||")
        {
            return "bool";
        }
        // Arithmetic operators
        if (l == r)
            return l;
        if (l == "int32" && r == "float64")
            return "float64";
        if (l == "float64" && r == "int32")
            return "float64";
        if (l == "int32" && r == "float32")
            return "float32";
        if (l == "float32" && r == "int32")
            return "float32";
        return "unknown";
    }

    return "unknown";
}

// True if `raw_type` can name a variant-pattern binding: a primitive, pod, enum,
// component, handle, the bare `Meta` placeholder, or a `<Pod>Meta` struct for a
// known pod. Any of these may also carry a trailing `[]`.
static bool is_known_variant_binding_type(const std::string &raw_type)
{
    std::string base = raw_type;
    if (base.size() > 2 && base.substr(base.size() - 2) == "[]")
        base = base.substr(0, base.size() - 2);

    // Qualified names (Mod::Type) are registered with '_' separators.
    auto to_underscore = [](std::string t) {
        size_t pos;
        while ((pos = t.find("::")) != std::string::npos)
            t.replace(pos, 2, "_");
        return t;
    };
    auto is_pod = [&](const std::string &t) {
        return g_data_type_fields.count(pod_key(t)) > 0 ||
               g_data_type_fields.count(to_underscore(t)) > 0;
    };

    static const std::set<std::string> primitives = {
        "string", "int", "int32", "float", "float32", "float64", "double", "bool", "void", "char"};
    if (primitives.count(base))
        return true;

    // Scalar meta bindings are written with the bare placeholder `Meta`.
    if (base == "Meta")
        return true;

    if (is_pod(base))
        return true;
    if (g_enum_types.count(base) || g_enum_types.count(to_underscore(base)))
        return true;
    if (DefSchema::instance().is_handle(base))
        return true;

    // Per-pod meta struct: `<Pod>Meta` is valid only when `<Pod>` is a known pod.
    if (base.size() > 4 && base.substr(base.size() - 4) == "Meta")
    {
        if (is_pod(base.substr(0, base.size() - 4)))
            return true;
    }

    return false;
}

// Walk an AST subtree and reject variant patterns that bind to an unknown type.
static void validate_variant_binding_types(ASTNode *node)
{
    if (!node)
        return;

    if (auto *match = dynamic_cast<MatchExpr *>(node))
    {
        for (const auto &arm : match->arms)
        {
            if (arm.pattern.kind != MatchPattern::Kind::Variant)
                continue;
            for (const auto &binding : arm.pattern.variant_bindings)
            {
                if (!is_known_variant_binding_type(binding.type))
                {
                    ErrorHandler::type_error(
                        "Unknown type '" + binding.type + "' for binding '" + binding.name +
                            "' in '" + arm.pattern.type_name + "(...)' match pattern",
                        arm.line);
                    exit(1);
                }
            }
        }
    }

    for (auto *child : node->get_child_nodes())
        validate_variant_binding_types(child);
}

// comp is nullptr for a top-level function
static void check_function_body(const FunctionDef &method, const Component *comp,
                                std::map<std::string, std::string> method_scope,
                                std::set<std::string> mutable_vars,
                                const std::set<std::string> &component_names,
                                const std::map<std::string, const Component *> &component_map)
{
    // bare Meta only works in a match binding
    for (const auto &p : method.params)
    {
        if (p.type == "Meta")
        {
            ErrorHandler::type_error("Parameter '" + p.name + "' of '" + method.name +
                                     "' is a bare 'Meta': write the pod's meta type, e.g. 'UserMeta'", method.line);
            exit(1);
        }
    }

    // Get expected return type for this method
    std::string expected_return = method.return_type.empty() ? "void" : normalize_type(method.return_type);

    // Track variables that have been moved from (can no longer be used)
    std::set<std::string> moved_vars;
    
    // Helper to extract variable name from expression (for move tracking)
    auto get_var_name = [](Expression* expr) -> std::string {
        if (auto id = dynamic_cast<Identifier*>(expr)) {
            return id->name;
        }
        return "";
    };
    
    // Helper to check if an expression uses a moved variable, and track moves from :expr
    std::function<void(Expression*, int)> check_moved_use;
    check_moved_use = [&](Expression* expr, int line) {
        if (!expr) return;
        
        if (auto id = dynamic_cast<Identifier*>(expr)) {
            if (moved_vars.count(id->name)) {
                ErrorHandler::type_error(
                    "Use of moved variable '" + id->name + "'. Variable was moved and can no longer be used.",
                    line);
                exit(1);
            }
        }
        else if (auto move_expr = dynamic_cast<MoveExpression*>(expr)) {
            // First check if the operand uses moved vars
            check_moved_use(move_expr->operand.get(), line);
            // Then mark the variable as moved
            std::string var = get_var_name(move_expr->operand.get());
            if (!var.empty()) {
                moved_vars.insert(var);
            }
        }
        else if (auto ref_expr = dynamic_cast<ReferenceExpression*>(expr)) {
            check_moved_use(ref_expr->operand.get(), line);
        }
        else if (auto bin = dynamic_cast<BinaryOp*>(expr)) {
            check_moved_use(bin->left.get(), line);
            check_moved_use(bin->right.get(), line);
        }
        else if (auto call = dynamic_cast<FunctionCall*>(expr)) {
            // Find if this is a component method call
            const FunctionDef* target_method = nullptr;
            if (comp) {
                for (const auto& m : comp->methods) {
                    if (m.name == call->name) {
                        target_method = &m;
                        break;
                    }
                }
                // a bare name that is no method, param, state or free function: say so here, not from the C++ compiler
                if (!target_method && !call->name.empty() && std::islower(static_cast<unsigned char>(call->name[0])) &&
                    call->name.find('.') == std::string::npos && call->name.find("::") == std::string::npos &&
                    !method_scope.count(call->name) && !resolve_free_function(call->name, method_scope, line)) {
                    ErrorHandler::type_error("Unknown function '" + call->name + "' in component '" + comp->name + "'", line);
                    exit(1);
                }
            } else {
                target_method = resolve_free_function(call->name, method_scope, line);
            }
            
            // Validate arguments and check for moved variables
            for (size_t i = 0; i < call->args.size(); ++i) {
                auto& arg = call->args[i];
                
                // Check if argument uses moved variables
                check_moved_use(arg.value.get(), line);
                
                // If arg.is_move is set (from :value syntax in CallArg), mark the variable as moved
                if (arg.is_move) {
                    std::string var = get_var_name(arg.value.get());
                    if (!var.empty()) {
                        moved_vars.insert(var);
                    }
                }
                
                // If we found the method, validate &/: usage
                if (target_method && i < target_method->params.size()) {
                    bool param_is_ref = target_method->params[i].is_reference;
                    
                    // Check for &arg (reference expression) - either via CallArg.is_reference or ReferenceExpression
                    bool arg_is_ref = arg.is_reference || dynamic_cast<ReferenceExpression*>(arg.value.get());
                    bool arg_is_move = arg.is_move || dynamic_cast<MoveExpression*>(arg.value.get());
                    
                    if (arg_is_ref && !param_is_ref) {
                        ErrorHandler::type_error(
                            "Argument " + std::to_string(i + 1) + " of '" + call->name +
                            "' is passed by reference (&) but parameter '" + target_method->params[i].name +
                            "' is not a reference type. Remove '&' or change parameter to '" +
                            target_method->params[i].type + "&'",
                            line);
                        exit(1);
                    }
                    // Check for :arg (move expression)
                    else if (arg_is_move && param_is_ref) {
                        ErrorHandler::type_error(
                            "Argument " + std::to_string(i + 1) + " of '" + call->name +
                            "' is passed by move (:) but parameter '" + target_method->params[i].name +
                            "' is a reference. Use '&' for reference or remove ':'",
                            line);
                        exit(1);
                    }
                }
            }
        }
        else if (auto member = dynamic_cast<MemberAccess*>(expr)) {
            check_moved_use(member->object.get(), line);
        }
        else if (auto idx = dynamic_cast<IndexAccess*>(expr)) {
            check_moved_use(idx->array.get(), line);
            check_moved_use(idx->index.get(), line);
        }
        else if (auto unary = dynamic_cast<UnaryOp*>(expr)) {
            check_moved_use(unary->operand.get(), line);
        }
        else if (auto ternary = dynamic_cast<TernaryOp*>(expr)) {
            check_moved_use(ternary->condition.get(), line);
            check_moved_use(ternary->true_expr.get(), line);
            check_moved_use(ternary->false_expr.get(), line);
        }
        else if (auto match = dynamic_cast<MatchExpr*>(expr)) {
            check_moved_use(match->subject.get(), line);
            for (const auto& arm : match->arms) {
                for (const auto& field : arm.pattern.fields) {
                    if (field.value) check_moved_use(field.value.get(), line);
                }
                check_moved_use(arm.body.get(), line);
            }
        }
        else if (auto postfix = dynamic_cast<PostfixOp*>(expr)) {
            check_moved_use(postfix->operand.get(), line);
        }
        else if (auto arr = dynamic_cast<ArrayLiteral*>(expr)) {
            for (auto& elem : arr->elements) check_moved_use(elem.get(), line);
        }
    };

    std::function<void(const std::unique_ptr<Statement> &, std::map<std::string, std::string> &)> check_stmt;

    // the statements of match arms in an expression, each arm with its bindings: a return there
    // leaves this function. An inline function's body is its own
    std::function<void(ASTNode *, const std::map<std::string, std::string> &)> check_arms;
    check_arms = [&](ASTNode *node, const std::map<std::string, std::string> &scope)
    {
        if (!node || dynamic_cast<LambdaExpr *>(node))
            return;
        auto *match = dynamic_cast<MatchExpr *>(node);
        if (!match)
        {
            for (auto *child : node->get_child_nodes())
                check_arms(child, scope);
            return;
        }
        check_arms(match->subject.get(), scope);
        for (auto &arm : match->arms)
        {
            auto *block = dynamic_cast<BlockExpr *>(arm.body.get());
            if (!block)
            {
                check_arms(arm.body.get(), scope);
                continue;
            }
            auto arm_scope = scope;
            for (const auto &binding : arm.pattern.variant_bindings)
                arm_scope[binding.name] = binding.type;
            for (const auto &field : arm.pattern.fields)
                if (!field.value)
                    arm_scope[field.name] = get_data_field_type(arm.pattern.type_name, field.name);
            for (const auto &s : block->statements)
                check_stmt(s, arm_scope);
        }
    };

    check_stmt = [&](const std::unique_ptr<Statement> &stmt, std::map<std::string, std::string> &current_scope)
    {
        for (auto *child : stmt->get_child_nodes())
            if (dynamic_cast<Expression *>(child))
                check_arms(child, current_scope);

        if (auto block = dynamic_cast<BlockStatement *>(stmt.get()))
        {
            for (const auto &s : block->statements)
                check_stmt(s, current_scope);
        }
        else if (auto decl = dynamic_cast<VarDeclaration *>(stmt.get()))
        {
            check_known_type(decl->type, method.type_params, decl->line);
            std::string type = normalize_type(decl->type);
            type_brace_literal(decl->initializer.get(), decl->type, decl->line);
            if (!decl->initializer)
                moved_vars.erase(decl->name);

            if (decl->initializer)
            {
                if (is_function_value_type(type))
                {
                    if (auto id = dynamic_cast<Identifier *>(decl->initializer.get()))
                    {
                        auto it = current_scope.find(id->name);
                        bool source_is_function_value =
                            (it != current_scope.end()) && is_function_value_type(normalize_type(it->second));

                        if (!source_is_function_value)
                        {
                            ErrorHandler::type_error(
                                "Function variable '" + decl->name + "' must use '&" + id->name +
                                "' when assigning a function name.",
                                decl->line);
                            exit(1);
                        }
                    }
                }

                // Check initializer for use of moved variables
                check_moved_use(decl->initializer.get(), decl->line);
                // a new variable, even one named like a moved one (say in an earlier loop), starts fresh
                moved_vars.erase(decl->name);
                
                // If this is a move (:=), mark the source variable as moved
                if (decl->is_move)
                {
                    std::string moved_var = get_var_name(decl->initializer.get());
                    if (!moved_var.empty()) {
                        moved_vars.insert(moved_var);
                    }
                }
                
                // Error: cannot create a reference to a moved value (Type& name := expr)
                if (decl->is_reference && decl->is_move)
                {
                    ErrorHandler::type_error(
                        "Cannot create reference to moved value. Use either 'Type& " + decl->name +
                        " = expr' (reference) or 'Type " + decl->name + " := expr' (move), not both.",
                        decl->line);
                    exit(1);
                }
                
                // Error: cannot copy a nocopy type (must use := or &)
                // Only applies when copying from another variable, not from function returns
                if (!decl->is_move && !decl->is_reference && DefSchema::instance().is_nocopy(type)
                    && dynamic_cast<Identifier*>(decl->initializer.get()))
                {
                    ErrorHandler::type_error(
                        "Cannot copy '" + type + "' - it is a nocopy type. Use '" + decl->name +
                        " := :source' (move) or '" + decl->name + " = &source' (reference) instead.",
                        decl->line);
                    exit(1);
                }
                
                std::string init = infer_expression_type(decl->initializer.get(), current_scope);
                if (init != "unknown" && !is_compatible_type(init, type) && !literal_fits(decl->initializer.get(), type))
                {
                    ErrorHandler::type_error(
                        "Variable '" + decl->name + "' expects '" + type + "' but got '" + init + "'" + yield_hint(decl->initializer.get(), init),
                        decl->line);
                    exit(1);
                }
            }
            current_scope[decl->name] = type;
            // Track mutability for const-correctness checks
            if (decl->is_mutable) {
                mutable_vars.insert(decl->name);
            }
        }
        else if (auto assign = dynamic_cast<Assignment *>(stmt.get()))
        {
            // locals without mut are const
            bool is_state = false;
            if (comp)
            {
                for (const auto &v : comp->state) if (v->name == assign->name) is_state = true;
                for (const auto &v : comp->params) if (v->name == assign->name) is_state = true;
            }
            bool is_ref_param = false;
            for (const auto &p : method.params) if (p.name == assign->name && p.is_reference) is_ref_param = true;
            if (!is_state && !is_ref_param && current_scope.count(assign->name) && !mutable_vars.count(assign->name))
            {
                ErrorHandler::type_error(
                    "Cannot modify immutable variable '" + assign->name + "'. Declare it as 'mut' to modify it",
                    assign->line);
                exit(1);
            }

            // Check if the target variable itself was moved
            if (moved_vars.count(assign->name)) {
                ErrorHandler::type_error(
                    "Assignment to moved variable '" + assign->name + "'. Variable was moved and can no longer be used.",
                    assign->line);
                exit(1);
            }
            
            std::string var_type = current_scope.count(assign->name) ? current_scope.at(assign->name) : "unknown";

            if (is_function_value_type(normalize_type(var_type)))
            {
                if (auto id = dynamic_cast<Identifier *>(assign->value.get()))
                {
                    auto it = current_scope.find(id->name);
                    bool source_is_function_value =
                        (it != current_scope.end()) && is_function_value_type(normalize_type(it->second));

                    if (!source_is_function_value)
                    {
                        ErrorHandler::type_error(
                            "Function variable '" + assign->name + "' must use '&" + id->name +
                            "' when assigning a function name.",
                            assign->line);
                        exit(1);
                    }
                }
            }
            
            // Check value for use of moved variables
            check_moved_use(assign->value.get(), assign->line);
            
            // If this is a move (:=), mark the source variable as moved
            if (assign->is_move)
            {
                std::string moved_var = get_var_name(assign->value.get());
                if (!moved_var.empty()) {
                    moved_vars.insert(moved_var);
                }
            }
            
            // Error: cannot copy a nocopy type (must use :=)
            // Only applies when copying from another variable, not from function returns
            if (!assign->is_move && DefSchema::instance().is_nocopy(var_type)
                && dynamic_cast<Identifier*>(assign->value.get()))
            {
                ErrorHandler::type_error(
                    "Cannot copy '" + var_type + "' - it is a nocopy type. Use '" + assign->name +
                    " := :source' (move) instead.",
                    assign->line);
                exit(1);
            }
            
            std::string val_type = infer_expression_type(assign->value.get(), current_scope);

            // Store the target type for code generation (needed for handle casts)
            assign->target_type = var_type;

            aim_repeat(assign->value.get(), var_type);
            if (var_type != "unknown" && val_type != "unknown")
            {
                if (!is_compatible_type(val_type, var_type) && !literal_fits(assign->value.get(), var_type))
                {
                    ErrorHandler::type_error(
                        "Assigning '" + val_type + "' to '" + assign->name + "' of type '" + var_type + "'",
                        assign->line);
                    exit(1);
                }
            }
        }
        else if (auto if_stmt = dynamic_cast<IfStatement *>(stmt.get()))
        {
            // Check condition for use of moved variables
            check_moved_use(if_stmt->condition.get(), if_stmt->line);
            // typed like any expression: method calls in it need their receiver's type for codegen
            infer_expression_type(if_stmt->condition.get(), current_scope);
            
            check_stmt(if_stmt->then_branch, current_scope);
            if (if_stmt->else_branch)
                check_stmt(if_stmt->else_branch, current_scope);
        }
        else if (auto while_stmt = dynamic_cast<WhileStatement *>(stmt.get()))
        {
            check_moved_use(while_stmt->condition.get(), while_stmt->line);
            std::string cond_type = normalize_type(infer_expression_type(while_stmt->condition.get(), current_scope));
            if (cond_type != "unknown" && cond_type != "bool")
            {
                ErrorHandler::type_error("while needs a bool condition, got '" + cond_type + "'", while_stmt->line);
                exit(1);
            }
            std::map<std::string, std::string> loop_scope = current_scope;
            check_stmt(while_stmt->body, loop_scope);
        }
        else if (auto for_range = dynamic_cast<ForRangeStatement *>(stmt.get()))
        {
            // Check range expressions for use of moved variables
            check_moved_use(for_range->start.get(), for_range->line);
            check_moved_use(for_range->end.get(), for_range->line);
            
            // Validate range expressions
            infer_expression_type(for_range->start.get(), current_scope);
            infer_expression_type(for_range->end.get(), current_scope);
            // Create new scope with loop variable
            std::map<std::string, std::string> loop_scope = current_scope;
            loop_scope[for_range->var_name] = "int32";
            check_stmt(for_range->body, loop_scope);
        }
        else if (auto for_each = dynamic_cast<ForEachStatement *>(stmt.get()))
        {
            // Check iterable for use of moved variables
            check_moved_use(for_each->iterable.get(), for_each->line);
            
            // Validate iterable and infer element type
            std::string iterable_type = infer_expression_type(for_each->iterable.get(), current_scope);
            std::map<std::string, std::string> loop_scope = current_scope;
            
            // Check if it's a map type - loop var is the key type
            auto [map_value_type, map_key_type] = extract_map_types(iterable_type);
            if (!map_value_type.empty())
            {
                loop_scope[for_each->var_name] = normalize_type(map_key_type);
            }
            else if (iterable_type.ends_with("[]"))
            {
                loop_scope[for_each->var_name] = iterable_type.substr(0, iterable_type.length() - 2);
                if (auto *lit = dynamic_cast<ArrayLiteral *>(for_each->iterable.get()))
                    lit->element_type = iterable_type.substr(0, iterable_type.length() - 2);
            }
            else
            {
                loop_scope[for_each->var_name] = "unknown";
            }
            check_stmt(for_each->body, loop_scope);
        }
        else if (auto idx_assign = dynamic_cast<IndexAssignment *>(stmt.get()))
        {
            // Check array, index, and value for use of moved variables
            check_moved_use(idx_assign->array.get(), idx_assign->line);
            check_moved_use(idx_assign->index.get(), idx_assign->line);
            check_moved_use(idx_assign->value.get(), idx_assign->line);
            
            // If this is a move (:=), mark the source variable as moved
            if (idx_assign->is_move)
            {
                std::string moved_var = get_var_name(idx_assign->value.get());
                if (!moved_var.empty()) {
                    moved_vars.insert(moved_var);
                }
            }
            
            // Type check index assignment: arr[i] = value or map[key] = value
            std::string array_type = infer_expression_type(idx_assign->array.get(), current_scope);
            std::string element_type = "unknown";
            std::string expected_key_type = "";
            bool is_map = false;
            
            // Check if it's a map type first
            auto [map_value_type, map_key_type] = extract_map_types(array_type);
            if (!map_value_type.empty())
            {
                element_type = normalize_type(map_value_type);
                expected_key_type = normalize_type(map_key_type);
                is_map = true;
            }
            // Extract element type from array type
            else if (array_type.ends_with("[]"))
            {
                element_type = array_type.substr(0, array_type.length() - 2);
            }
            else if (array_type.back() == ']')
            {
                // Fixed-size array like int32[10]
                size_t bracket_pos = array_type.find('[');
                if (bracket_pos != std::string::npos)
                {
                    element_type = array_type.substr(0, bracket_pos);
                }
            }
            
            std::string value_type = infer_expression_type(idx_assign->value.get(), current_scope);
            
            // xs[k] = 0 on an int64[] (or a float[]): the literal fits, as it does in a declaration
            if (element_type != "unknown" && !is_compatible_type(element_type, value_type) &&
                !literal_fits(idx_assign->value.get(), element_type))
            {
                ErrorHandler::type_error(
                    "Cannot assign '" + value_type + "' to " + (is_map ? "map" : "array") + " element of type '" + element_type + "'",
                    idx_assign->line);
                exit(1);
            }
            
            // Validate index/key type
            std::string index_type = infer_expression_type(idx_assign->index.get(), current_scope);
            if (is_map)
            {
                // Map key type must match
                if (!is_compatible_type(expected_key_type, index_type) && index_type != "unknown")
                {
                    ErrorHandler::type_error(
                        "Map key must be '" + expected_key_type + "', got '" + index_type + "'",
                        idx_assign->line);
                    exit(1);
                }
            }
            else if (index_type != "int32" && index_type != "float64" && index_type != "float32" && index_type != "unknown" && !is_enum_type(index_type))
            {
                ErrorHandler::type_error("Array index must be numeric, got '" + index_type + "'", idx_assign->line);
                exit(1);
            }
        }
        else if (auto member_assign = dynamic_cast<MemberAssignment *>(stmt.get()))
        {
            // Check object and value for use of moved variables
            check_moved_use(member_assign->object.get(), member_assign->line);
            check_moved_use(member_assign->value.get(), member_assign->line);
            
            // If this is a move (:=), mark the source variable as moved
            if (member_assign->is_move)
            {
                std::string moved_var = get_var_name(member_assign->value.get());
                if (!moved_var.empty()) {
                    moved_vars.insert(moved_var);
                }
            }
            
            // Type check member assignment: obj.member = value
            // Check if we're trying to assign to a child component's member (not allowed)
            // This includes both direct access (comp.member) and indexed access (arr[i].member)
            
            // Get the immediate object being accessed (before the final .member)
            Expression* immediate_obj = member_assign->object.get();
            
            // Infer the type of the immediate object
            std::string obj_type = infer_expression_type(immediate_obj, current_scope);
            
            // Check if the object is a component type
            if (component_names.count(obj_type)) {
                // Build a descriptive error message
                std::string access_desc;
                if (auto id = dynamic_cast<Identifier*>(immediate_obj)) {
                    access_desc = id->name;
                } else if (auto idx = dynamic_cast<IndexAccess*>(immediate_obj)) {
                    if (auto arr_id = dynamic_cast<Identifier*>(idx->array.get())) {
                        access_desc = arr_id->name + "[...]";
                    } else {
                        access_desc = "array element";
                    }
                } else if (auto ma = dynamic_cast<MemberAccess*>(immediate_obj)) {
                    access_desc = "nested member";
                } else {
                    access_desc = "expression";
                }
                
                ErrorHandler::type_error(
                    "Cannot assign to member '" + member_assign->member + "' of component '" + obj_type +
                    "' (via " + access_desc + "). Component state can only be modified from within the "
                    "component itself. Use a public method like 'set" +
                    std::string(1, (char)std::toupper(member_assign->member[0])) +
                    member_assign->member.substr(1) + "()' instead.",
                    member_assign->line);
                exit(1);
            }
            
            if (is_data_type(obj_type))
                require_data_field(obj_type, member_assign->member, member_assign->line);

            // Validate the value type
            infer_expression_type(member_assign->value.get(), current_scope);
        }
        else if (auto emit_stmt = dynamic_cast<EmitStatement *>(stmt.get()))
        {
            if (!comp)
            {
                ErrorHandler::type_error("'emit' is only allowed inside a component", emit_stmt->line);
                exit(1);
            }

            const SignalDef *signal = nullptr;
            for (const auto &candidate : comp->signals)
            {
                if (candidate.name == emit_stmt->signal_name)
                {
                    signal = &candidate;
                    break;
                }
            }

            if (!signal)
            {
                ErrorHandler::type_error(
                    "Unknown signal '" + emit_stmt->signal_name + "' in emit statement",
                    emit_stmt->line);
                exit(1);
            }

            if (emit_stmt->args.size() != signal->params.size())
            {
                ErrorHandler::type_error(
                    "Signal '" + signal->name + "' expects " + std::to_string(signal->params.size()) +
                    " argument(s), got " + std::to_string(emit_stmt->args.size()),
                    emit_stmt->line);
                exit(1);
            }

            for (size_t i = 0; i < emit_stmt->args.size(); ++i)
            {
                check_moved_use(emit_stmt->args[i].get(), emit_stmt->line);
                std::string actual = infer_expression_type(emit_stmt->args[i].get(), current_scope);
                std::string expected = normalize_type(signal->params[i].type);
                aim_repeat(emit_stmt->args[i].get(), expected);
                if (actual != "unknown" && !is_compatible_type(actual, expected) && !literal_fits(emit_stmt->args[i].get(), expected))
                {
                    ErrorHandler::type_error(
                        "Signal '" + signal->name + "' argument " + std::to_string(i + 1) +
                        " expects '" + expected + "' but got '" + actual + "'",
                        emit_stmt->line);
                    exit(1);
                }
            }
        }
        else if (auto expr_stmt = dynamic_cast<ExpressionStatement *>(stmt.get()))
        {
            // Check expression for use of moved variables
            check_moved_use(expr_stmt->expression.get(), expr_stmt->line);

            // Enforce mutability for increment/decrement on local variables
            if (auto postfix = dynamic_cast<PostfixOp *>(expr_stmt->expression.get()))
            {
                if ((postfix->op == "++" || postfix->op == "--") &&
                    dynamic_cast<Identifier *>(postfix->operand.get()))
                {
                    auto *id = dynamic_cast<Identifier *>(postfix->operand.get());
                    if (id && !mutable_vars.count(id->name))
                    {
                        ErrorHandler::type_error(
                            "Cannot modify immutable variable '" + id->name + "'. Declare it as 'mut' to use " + postfix->op,
                            expr_stmt->line);
                        exit(1);
                    }
                }
            }
            else if (auto unary = dynamic_cast<UnaryOp *>(expr_stmt->expression.get()))
            {
                if ((unary->op == "++" || unary->op == "--") &&
                    dynamic_cast<Identifier *>(unary->operand.get()))
                {
                    auto *id = dynamic_cast<Identifier *>(unary->operand.get());
                    if (id && !mutable_vars.count(id->name))
                    {
                        ErrorHandler::type_error(
                            "Cannot modify immutable variable '" + id->name + "'. Declare it as 'mut' to use " + unary->op,
                            expr_stmt->line);
                        exit(1);
                    }
                }
            }
            
            // Check for calling mutating methods on const component variables
            if (auto call = dynamic_cast<FunctionCall *>(expr_stmt->expression.get()))
            {
                size_t dot_pos = call->name.rfind('.');
                if (dot_pos != std::string::npos)
                {
                    std::string obj_name = call->name.substr(0, dot_pos);
                    std::string method_name = call->name.substr(dot_pos + 1);
                    
                    // Check if obj_name is a local variable (in scope)
                    if (current_scope.count(obj_name))
                    {
                        std::string obj_type = current_scope.at(obj_name);

                        // an array, map or string changed in place needs mut too
                        static const std::set<std::string> changes_it = {
                            "push", "pop", "remove", "clear", "sort", "reserve", "append", "erase", "fill"};
                        bool container = obj_type.ends_with("]") || obj_type == "string";
                        if (container && changes_it.count(method_name) && !mutable_vars.count(obj_name))
                        {
                            ErrorHandler::type_error(
                                "Cannot modify immutable variable '" + obj_name + "' with " + method_name +
                                "(). Declare it as 'mut' to modify it",
                                expr_stmt->line);
                            exit(1);
                        }

                        // Check if it's a component type and the variable is not mutable
                        if (component_map.count(obj_type) && !mutable_vars.count(obj_name))
                        {
                            // Check if the method is mutating (modifies state)
                            const Component* target_comp = component_map.at(obj_type);
                            for (const auto& m : target_comp->methods)
                            {
                                if (m.name == method_name)
                                {
                                    // Check if this method modifies any state
                                    std::set<std::string> modified_vars;
                                    m.collect_modifications(modified_vars);
                                    
                                    if (!modified_vars.empty())
                                    {
                                        ErrorHandler::type_error(
                                            "Cannot call mutating method '" + method_name +
                                            "' on const component variable '" + obj_name +
                                            "'. Declare as 'mut " + obj_type + " " + obj_name +
                                            "' to allow mutation.",
                                            expr_stmt->line);
                                        exit(1);
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            
            // Validate expression type
            infer_expression_type(expr_stmt->expression.get(), current_scope);
        }
        else if (auto ret_stmt = dynamic_cast<ReturnStatement *>(stmt.get()); ret_stmt && ret_stmt->is_yield)
        {
            // the arm's value, typed with the match
            if (ret_stmt->value)
                check_moved_use(ret_stmt->value.get(), ret_stmt->line);
        }
        else if (auto ret_stmt = dynamic_cast<ReturnStatement *>(stmt.get()))
        {
            // Validate return type matches method's declared return type
            if (ret_stmt->value)
            {
                // Check return value for use of moved variables
                check_moved_use(ret_stmt->value.get(), ret_stmt->line);

                // Has a return value
                if (expected_return == "void")
                {
                    ErrorHandler::type_error(
                        "Cannot return a value from void function '" + method.name + "'",
                        ret_stmt->line);
                    exit(1);
                }
                std::string actual_return = infer_expression_type(ret_stmt->value.get(), current_scope);
                aim_repeat(ret_stmt->value.get(), expected_return);
                if (actual_return != "unknown" && !is_compatible_type(actual_return, expected_return) && !literal_fits(ret_stmt->value.get(), expected_return))
                {
                    ErrorHandler::type_error(
                        "Function '" + method.name + "' expects return type '" + expected_return +
                        "' but got '" + actual_return + "'",
                        ret_stmt->line);
                    exit(1);
                }
            }
            else
            {
                // No return value (bare 'return;')
                if (expected_return != "void")
                {
                    ErrorHandler::type_error(
                        "Function '" + method.name + "' must return a value of type '" + expected_return + "'",
                        ret_stmt->line);
                    exit(1);
                }
            }
        }
    };

    for (const auto &stmt : method.body)
    {
        check_stmt(stmt, method_scope);
    }
}

// Leading identifier of an expression string ("items[i].name" -> "items")
static std::string leading_identifier(const std::string &text)
{
    size_t k = 0;
    while (k < text.size() && (std::isalnum(static_cast<unsigned char>(text[k])) || text[k] == '_'))
        k++;
    return text.substr(0, k);
}

// Variable at the root of `a.b[i].c`
static std::string root_identifier(Expression *expr)
{
    while (expr)
    {
        if (auto *id = dynamic_cast<Identifier *>(expr))
            return id->name;
        if (auto *member = dynamic_cast<MemberAccess *>(expr))
            expr = member->object.get();
        else if (auto *idx = dynamic_cast<IndexAccess *>(expr))
            expr = idx->array.get();
        else
            break;
    }
    return "";
}

// two locals with one name in the same block, or a local named like a parameter: the C++ won't
// build, so it's an error here. each block, branch and loop body starts a fresh set of names
static void check_duplicate_locals(ASTNode *node, std::set<std::string> &block, const std::string &where)
{
    if (!node)
        return;
    if (auto *decl = dynamic_cast<VarDeclaration *>(node))
    {
        check_duplicate_locals(decl->initializer.get(), block, where);
        if (!block.insert(decl->name).second)
        {
            ErrorHandler::type_error("'" + decl->name + "' is already declared in this block of " + where +
                                         "; give the new one another name",
                                     decl->line);
            exit(1);
        }
        return;
    }
    if (dynamic_cast<BlockStatement *>(node) || dynamic_cast<BlockExpr *>(node))
    {
        std::set<std::string> inner;
        for (auto *child : node->get_child_nodes())
            check_duplicate_locals(child, inner, where);
        return;
    }
    bool is_stmt = dynamic_cast<Statement *>(node) != nullptr;
    for (auto *child : node->get_child_nodes())
    {
        if (is_stmt && dynamic_cast<Statement *>(child))
        {
            std::set<std::string> inner;
            check_duplicate_locals(child, inner, where);
        }
        else
            check_duplicate_locals(child, block, where);
    }
}

static void check_duplicate_locals(const FunctionDef &fn)
{
    std::set<std::string> top;
    for (const auto &param : fn.params)
        top.insert(param.name);
    std::string where = fn.test_name.empty() ? "'" + fn.name + "'" : fn.display_name();
    for (const auto &stmt : fn.body)
        check_duplicate_locals(stmt.get(), top, where);
}

// only params and locals are visible
static void check_free_function_names(const FunctionDef &fn, const std::set<std::string> &component_names)
{
    using Scope = std::map<std::string, bool>;  // name -> is mutable
    const std::map<std::string, std::string> no_scope;

    auto is_known_type = [&](const std::string &name) {
        return is_enum_type(name) || is_data_type(name) || component_names.count(name) ||
               DefSchema::instance().lookup_type(name) != nullptr || DefSchema::instance().is_handle(name) ||
               std::find(fn.type_params.begin(), fn.type_params.end(), name) != fn.type_params.end();
    };

    auto check_name = [&](const std::string &name, const Scope &scope, int line) {
        if (name.empty() || scope.count(name))
            return;
        if (std::isupper(static_cast<unsigned char>(name[0])) ? is_known_type(name)
                                                                : resolve_free_function(name, no_scope, line) != nullptr)
            return;
        // a built-in type with shared methods: string.fromBytes(...), int.parse(...)
        if (DefSchema::instance().lookup_type(name) != nullptr)
            return;
        ErrorHandler::type_error("Unknown identifier '" + name + "' in " + (fn.test_name.empty() ? "function '" + fn.name + "'" : fn.display_name()), line);
        exit(1);
    };

    auto check_mutable = [&](const std::string &name, const Scope &scope, int line) {
        auto it = scope.find(name);
        if (it != scope.end() && !it->second)
        {
            ErrorHandler::type_error(
                "Cannot modify immutable variable '" + name + "'. Declare it as 'mut' to modify it", line);
            exit(1);
        }
    };

    std::function<void(Statement *, Scope &)> check_stmt;
    std::function<void(Expression *, const Scope &, int)> check_expr;

    check_expr = [&](Expression *expr, const Scope &scope, int line) {
        if (!expr)
            return;
        if (expr->line > 0)
            line = expr->line;

        if (auto *id = dynamic_cast<Identifier *>(expr))
        {
            check_name(id->name, scope, line);
        }
        else if (auto *call = dynamic_cast<FunctionCall *>(expr))
        {
            if (call->line > 0)
                line = call->line;
            if (call->name.find('.') != std::string::npos)
            {
                // receiver must be in scope
                std::string base = leading_identifier(call->name);
                if (!base.empty() && std::islower(static_cast<unsigned char>(base[0])))
                    check_name(base, scope, line);
            }
            else if (!scope.count(call->name) && !((call->name == "expect" || call->name == "mount") && !fn.test_name.empty()))
            {
                const FunctionDef *target = resolve_free_function(call->name, no_scope, line);
                if (!target && call->name == "expect")
                {
                    ErrorHandler::type_error("expect only works inside a test block: test \"what it checks\" { expect(...); }", line);
                    exit(1);
                }
                if (!target && call->name == "mount")
                {
                    ErrorHandler::type_error("mount only works inside a test block: test \"what it checks\" { Mounted m = mount(Counter()); }", line);
                    exit(1);
                }
                if (!target)
                {
                    ErrorHandler::type_error("Unknown function '" + call->name + "' in " + (fn.test_name.empty() ? "function '" + fn.name + "'" : fn.display_name()), line);
                    exit(1);
                }
                // `&x` into a `mut T&` param modifies x
                for (size_t i = 0; i < call->args.size() && i < target->params.size(); ++i)
                {
                    const auto &param = target->params[i];
                    if (call->args[i].is_reference && param.is_mutable && param.is_reference)
                        check_mutable(root_identifier(call->args[i].value.get()), scope, line);
                }
            }
            for (auto &arg : call->args)
                check_expr(arg.value.get(), scope, line);
        }
        else if (auto *str = dynamic_cast<StringLiteral *>(expr))
        {
            for (const auto &part : str->parse())
                if (part.expr)
                    check_expr(part.expr.get(), scope, line);
        }
        else if (auto *match = dynamic_cast<MatchExpr *>(expr))
        {
            if (match->line > 0)
                line = match->line;
            check_expr(match->subject.get(), scope, line);
            for (auto &arm : match->arms)
            {
                Scope arm_scope = scope;
                for (auto &field : arm.pattern.fields)
                {
                    if (field.value)
                        check_expr(field.value.get(), scope, arm.line);
                    else
                        arm_scope[field.name] = false;
                }
                for (const auto &binding : arm.pattern.variant_bindings)
                    arm_scope[binding.name] = false;
                check_expr(arm.body.get(), arm_scope, arm.line);
            }
        }
                else if (auto *lam = dynamic_cast<LambdaExpr *>(expr))
        {
            Scope inner = scope;
            inner[lam->param] = false;   // the element: read, never assigned
            check_expr(lam->body.get(), inner, line);
        }
        else if (auto *block = dynamic_cast<BlockExpr *>(expr))
        {
            Scope inner = scope;
            for (auto &s : block->statements)
                check_stmt(s.get(), inner);
        }
        else
        {
            for (auto *child : expr->get_children())
                check_expr(child, scope, line);
        }
    };

    check_stmt = [&](Statement *stmt, Scope &scope) {
        if (!stmt)
            return;
        int line = stmt->line;

        if (auto *decl = dynamic_cast<VarDeclaration *>(stmt))
        {
            check_expr(decl->initializer.get(), scope, line);
            scope[decl->name] = decl->is_mutable;
        }
        else if (auto *assign = dynamic_cast<Assignment *>(stmt))
        {
            check_name(assign->name, scope, line);
            check_mutable(assign->name, scope, line);
            check_expr(assign->value.get(), scope, line);
        }
        else if (auto *idx_assign = dynamic_cast<IndexAssignment *>(stmt))
        {
            check_expr(idx_assign->array.get(), scope, line);
            check_mutable(root_identifier(idx_assign->array.get()), scope, line);
            check_expr(idx_assign->index.get(), scope, line);
            check_expr(idx_assign->value.get(), scope, line);
        }
        else if (auto *member_assign = dynamic_cast<MemberAssignment *>(stmt))
        {
            check_expr(member_assign->object.get(), scope, line);
            check_mutable(root_identifier(member_assign->object.get()), scope, line);
            check_expr(member_assign->value.get(), scope, line);
        }
        else if (auto *block = dynamic_cast<BlockStatement *>(stmt))
        {
            Scope inner = scope;
            for (auto &s : block->statements)
                check_stmt(s.get(), inner);
        }
        else if (dynamic_cast<EmitStatement *>(stmt))
        {
            ErrorHandler::type_error("'emit' is only allowed inside a component (function '" + fn.name + "')", line);
            exit(1);
        }
        else if (auto *while_stmt = dynamic_cast<WhileStatement *>(stmt))
        {
            check_expr(while_stmt->condition.get(), scope, line);
            Scope inner = scope;
            check_stmt(while_stmt->body.get(), inner);
        }
        else if (auto *for_range = dynamic_cast<ForRangeStatement *>(stmt))
        {
            check_expr(for_range->start.get(), scope, line);
            check_expr(for_range->end.get(), scope, line);
            Scope inner = scope;
            inner[for_range->var_name] = false;
            check_stmt(for_range->body.get(), inner);
        }
        else if (auto *for_each = dynamic_cast<ForEachStatement *>(stmt))
        {
            check_expr(for_each->iterable.get(), scope, line);
            Scope inner = scope;
            inner[for_each->var_name] = false;
            check_stmt(for_each->body.get(), inner);
        }
        else
        {
            // if, return, expression statements
            for (auto *child : stmt->get_child_nodes())
            {
                if (auto *child_expr = dynamic_cast<Expression *>(child))
                {
                    check_expr(child_expr, scope, line);
                }
                else if (auto *child_stmt = dynamic_cast<Statement *>(child))
                {
                    Scope inner = scope;
                    check_stmt(child_stmt, inner);
                }
            }
        }
    };

    Scope scope;
    for (const auto &param : fn.params)
        scope[param.name] = param.is_mutable;
    for (const auto &stmt : fn.body)
        check_stmt(stmt.get(), scope);
}

// every pod and enum by name, with their fields' types; validate_types does it too, the view
// check runs before it and needs them to type an attribute like width={d.hole}
void register_types(const std::vector<Component> &components,
                    const std::vector<std::unique_ptr<EnumDef>> &global_enums,
                    const std::vector<std::unique_ptr<DataDef>> &global_data)
{
    // Collect all enum type names (for enum <-> int conversion checking)
    g_enum_types.clear();
    g_data_type_fields.clear();
    g_pod_modules.clear();
    g_data_type_field_types.clear();
    g_union_alts.clear();
    
    // Add global enums
    for (const auto &e : global_enums)
    {
        g_enum_types.insert(e->name);
        if (!e->module_name.empty())
            g_enum_types.insert(e->module_name + "::" + e->name);
    }
    
    // Add component enums
    for (const auto &comp : components)
    {
        for (const auto &e : comp.enums)
        {
            g_enum_types.insert(e->name);
            // Also add qualified name for shared enums
            if (e->is_shared)
            {
                g_enum_types.insert(comp.name + "." + e->name);
            }
        }
    }

    // Add global data types and fields. The bare name is the pod outside every module when there
    // is one: code outside the modules means that one, and a module's pod of the same name is
    // still its module's own (Module_Name, pod_key)
    std::set<std::string> plain;
    for (const auto &d : global_data)
        if (d->module_name.empty())
            plain.insert(d->name);
    for (const auto &d : global_data)
    {
        std::set<std::string> fields;
        std::map<std::string, std::string> field_types;
        for (const auto &f : d->fields)
        {
            fields.insert(f.name);
            field_types[f.name] = f.type;
        }
        bool bare = d->module_name.empty() || !plain.count(d->name);
        if (bare)
        {
            g_data_type_fields[d->name] = fields;
            g_data_type_field_types[d->name] = field_types;
        }
        g_pod_modules[d->name].insert(d->module_name);
        if (!d->module_name.empty())
        {
            g_data_type_fields[d->module_name + "_" + d->name] = fields;
            g_data_type_field_types[d->module_name + "_" + d->name] = field_types;
        }
        if (d->is_union)
        {
            std::set<std::string> alts;
            for (const auto &alt : d->alts)
                alts.insert(alt.name);
            if (bare)
                g_union_alts[d->name] = alts;
            if (!d->module_name.empty())
                g_union_alts[d->module_name + "_" + d->name] = alts;
        }
    }

    // Add component-local data types and fields
    for (const auto &comp : components)
    {
        for (const auto &d : comp.data)
        {
            std::set<std::string> fields;
            std::map<std::string, std::string> field_types;
            for (const auto &f : d->fields)
            {
                fields.insert(f.name);
                field_types[f.name] = f.type;
            }
            g_data_type_fields[d->name] = fields;
            g_data_type_fields[comp.name + "_" + d->name] = fields;
            g_data_type_field_types[d->name] = field_types;
            g_data_type_field_types[comp.name + "_" + d->name] = field_types;
            if (!comp.module_name.empty())
            {
                g_data_type_fields[comp.module_name + "_" + comp.name + "_" + d->name] = fields;
                g_data_type_field_types[comp.module_name + "_" + comp.name + "_" + d->name] = field_types;
            }
        }
    }
}

void validate_types(const std::vector<Component> &components,
                    const std::vector<std::unique_ptr<EnumDef>> &global_enums,
                    const std::vector<std::unique_ptr<DataDef>> &global_data,
                    const std::vector<std::unique_ptr<FunctionDef>> &global_functions,
                    const std::map<std::string, std::set<std::string>> &file_imports)
{
    g_free_functions.clear();
    for (const auto &fn : global_functions)
        g_free_functions.push_back(fn.get());
    g_file_imports = &file_imports;

    std::set<std::string> component_names;
    std::map<std::string, const Component*> component_map;
    for (const auto &c : components) {
        if (DefSchema::instance().is_handle(c.name))
        {
            ErrorHandler::type_error(
                "Component name '" + c.name +
                "' conflicts with built-in handle type from defs. "
                "Rename the component to avoid collisions with standard library types.",
                c.line);
            exit(1);
        }

        component_names.insert(c.name);
        component_map[c.name] = &c;
        g_component_names.insert(c.name);
        g_components.emplace(c.name, &c);
        if (!c.module_name.empty())
        {
            g_component_names.insert(c.module_name + "_" + c.name);
            g_components[c.module_name + "_" + c.name] = &c;
        }
    }

    // Validate global data type fields - they cannot contain no-copy types
    validate_data_fields_no_copy(global_data);

    register_types(components, global_enums, global_data);
    check_data_field_defaults(global_data);

    // a union's alternatives are pods (not unions, not primitives), each once, each tag once
    for (const auto &d : global_data)
    {
        if (!d->is_union)
            continue;
        std::set<std::string> seen_types, seen_tags;
        for (const auto &alt : d->alts)
        {
            if (!is_data_type(alt.name) || g_union_alts.count(alt.name))
            {
                ErrorHandler::type_error("Union '" + d->name + "': '" + alt.type + "' is not a pod. Every alternative of a union is a pod");
                exit(1);
            }
            if (!seen_types.insert(alt.name).second)
            {
                ErrorHandler::type_error("Union '" + d->name + "': pod '" + alt.name + "' is an alternative twice. Give one alternative several tags instead: \"a\" | \"b\" => " + alt.name + ";");
                exit(1);
            }
            for (const auto &tag : alt.tags)
                if (!seen_tags.insert(tag).second)
                {
                    ErrorHandler::type_error("Union '" + d->name + "': tag \"" + tag + "\" means two alternatives");
                    exit(1);
                }
        }
    }


    // Now that every pod/enum type is registered, check that variant match
    // patterns bind to real types (method bodies and reactive view content).
    for (const auto &comp : components)
    {
        for (const auto &method : comp.methods)
            for (const auto &stmt : method.body)
                validate_variant_binding_types(stmt.get());
        for (const auto &root : comp.render_roots)
            validate_variant_binding_types(root.get());
    }

    for (const auto &comp : components)
    {
        g_ctx_module = comp.module_name;
        g_ctx_file = comp.source_file;
        ErrorHandler::current_file = comp.source_file;
        g_ctx_component = &comp;

        for (const auto &param : comp.params)
            check_known_type(param->type, {}, comp.line);
        for (const auto &var : comp.state)
        {
            check_known_type(var->type, {}, var->line);
            type_brace_literal(var->initializer.get(), var->type, var->line);
        }
        for (const auto &method : comp.methods)
        {
            for (const auto &p : method.params)
                check_known_type(p.type, method.type_params, method.line);
            check_known_type(method.return_type, method.type_params, method.line);
            check_duplicate_locals(method);
        }

        std::map<std::string, std::string> scope;

        // Validate data type fields - they cannot contain no-copy types
        validate_data_fields_no_copy(comp.data);
        check_data_field_defaults(comp.data);
        ErrorHandler::current_file = comp.source_file;

        // Check component parameter types and their default values
        for (const auto &param : comp.params)
        {
            std::string type = normalize_type(param->type);

            // Disallow pub on reference parameters - references point to parent's data
            // and should never be exposed to third parties
            if (param->is_public && param->is_reference)
            {
                ErrorHandler::type_error(
                    "Reference parameter '" + param->name + "' cannot be public. References point to the "
                    "parent's data and exposing them would break encapsulation.");
                exit(1);
            }

            if (param->default_value)
            {
                std::string init = infer_expression_type(param->default_value.get(), scope);
                if (init != "unknown" && !is_compatible_type(init, type) && !literal_fits(param->default_value.get(), type))
                {
                    ErrorHandler::type_error(
                        "Parameter '" + param->name + "' expects '" + type + "' but initialized with '" + init + "'");
                    exit(1);
                }
            }
            scope[param->name] = type;
        }

        for (const auto &var : comp.state)
        {
            std::string type = normalize_type(var->type);

            // Disallow pub on reference state variables for the same reason
            if (var->is_public && var->is_reference)
            {
                ErrorHandler::type_error(
                    "Reference variable '" + var->name + "' cannot be public. References point to other data "
                    "and exposing them would break encapsulation.");
                exit(1);
            }

            // Disallow uninitialized references (they must be bound immediately)
            if (var->is_reference && !var->initializer)
            {
                ErrorHandler::type_error(
                    "Reference variable '" + var->name + "' must be initialized. References cannot be left unbound.");
                exit(1);
            }

            // Disallow storing references to child component properties (upward references)
            if (var->is_reference && var->initializer)
            {
                if (auto member = dynamic_cast<MemberAccess *>(var->initializer.get()))
                {
                    if (auto id = dynamic_cast<Identifier *>(member->object.get()))
                    {
                        auto it = scope.find(id->name);
                        if (it != scope.end())
                        {
                            std::string owner_type = it->second;
                            if (component_names.count(owner_type))
                            {
                                ErrorHandler::type_error(
                                    "Storing reference to child component property is not allowed (upward reference): " +
                                    var->name + " = " + id->name + "." + member->member);
                                exit(1);
                            }
                        }
                    }
                }
            }

            if (var->initializer)
            {
                if (is_function_value_type(type))
                {
                    if (auto id = dynamic_cast<Identifier *>(var->initializer.get()))
                    {
                        auto it = scope.find(id->name);
                        bool source_is_function_value =
                            (it != scope.end()) && is_function_value_type(normalize_type(it->second));

                        if (!source_is_function_value)
                        {
                            ErrorHandler::type_error(
                                "Function variable '" + var->name + "' must use '&" + id->name +
                                "' when assigning a function name."
                            );
                            exit(1);
                        }
                    }
                }

                // Check for move expression in initializer (:expr)
                if (dynamic_cast<MoveExpression*>(var->initializer.get()))
                {
                    var->is_move = true;
                }
                
                // Error: cannot create a reference to a moved value (Type& name := :expr)
                if (var->is_reference && var->is_move)
                {
                    ErrorHandler::type_error(
                        "Cannot create reference to moved value. Use either 'Type& " + var->name +
                        " = expr' (reference) or 'Type " + var->name + " := :expr' (move), not both.",
                        var->line);
                    exit(1);
                }
                
                // Error: cannot copy a nocopy type (must use := or &)
                // Only applies when copying from another variable, not from function returns
                if (!var->is_move && !var->is_reference && DefSchema::instance().is_nocopy(type)
                    && dynamic_cast<Identifier*>(var->initializer.get()))
                {
                    ErrorHandler::type_error(
                        "Cannot copy '" + type + "' - it is a nocopy type. Use '" + var->name +
                        " := :source' (move) or '" + var->name + " = &source' (reference) instead.",
                        var->line);
                    exit(1);
                }
                
                std::string init = infer_expression_type(var->initializer.get(), scope);
                if (init != "unknown" && !is_compatible_type(init, type) && !literal_fits(var->initializer.get(), type))
                {
                    ErrorHandler::type_error(
                        "Variable '" + var->name + "' expects '" + type + "' but initialized with '" + init + "'" + yield_hint(var->initializer.get(), init));
                    exit(1);
                }
            }
            scope[var->name] = type;
        }

        // Validate listen bindings against target component signals.
        for (const auto &listen : comp.listen_entries)
        {
            if (!scope.count(listen.target_name))
            {
                ErrorHandler::type_error(
                    "Unknown listen target '" + listen.target_name + "' in component '" + comp.name + "'",
                    listen.line);
                exit(1);
            }

            std::string target_type = scope.at(listen.target_name);
            std::string target_name = target_type;
            std::string target_module;

            size_t dcolon = target_name.find("::");
            if (dcolon != std::string::npos)
            {
                target_module = target_name.substr(0, dcolon);
                target_name = target_name.substr(dcolon + 2);
            }

            const Component *target_comp = nullptr;
            if (!target_module.empty())
            {
                for (const auto &candidate : components)
                {
                    if (candidate.module_name == target_module && candidate.name == target_name)
                    {
                        target_comp = &candidate;
                        break;
                    }
                }
            }
            if (!target_comp)
            {
                for (const auto &candidate : components)
                {
                    if (!comp.module_name.empty() && candidate.module_name == comp.module_name && candidate.name == target_name)
                    {
                        target_comp = &candidate;
                        break;
                    }
                }
            }
            if (!target_comp && component_map.count(target_name))
            {
                target_comp = component_map.at(target_name);
            }

            if (!target_comp)
            {
                ErrorHandler::type_error(
                    "Listen target '" + listen.target_name + "' is not a known component type",
                    listen.line);
                exit(1);
            }

            const SignalDef *signal = nullptr;
            for (const auto &candidate : target_comp->signals)
            {
                if (candidate.name == listen.signal_name)
                {
                    signal = &candidate;
                    break;
                }
            }

            if (!signal)
            {
                ErrorHandler::type_error(
                    "Component '" + target_comp->name + "' has no signal named '" + listen.signal_name + "'",
                    listen.line);
                exit(1);
            }

            if (comp.module_name != target_comp->module_name && !signal->is_public)
            {
                ErrorHandler::type_error(
                    "Signal '" + listen.signal_name + "' on component '" + target_comp->name +
                    "' is not public. Add 'pub signal " + listen.signal_name + "(...)' to listen from another module",
                    listen.line);
                exit(1);
            }

            if (listen.param_types.size() > signal->params.size())
            {
                ErrorHandler::type_error(
                    "Listener for '" + listen.target_name + "." + listen.signal_name +
                    "' accepts at most " + std::to_string(signal->params.size()) + " parameter(s) but got " +
                    std::to_string(listen.param_types.size()),
                    listen.line);
                exit(1);
            }

            for (size_t i = 0; i < listen.param_types.size(); ++i)
            {
                std::string expected = normalize_type(signal->params[i].type);
                std::string actual = normalize_type(listen.param_types[i]);
                if (!is_compatible_type(actual, expected) || !is_compatible_type(expected, actual))
                {
                    ErrorHandler::type_error(
                        "Listener parameter " + std::to_string(i + 1) + " for signal '" + listen.signal_name +
                        "' must be '" + expected + "', got '" + actual + "'",
                        listen.line);
                    exit(1);
                }
            }
        }

        for (const auto &method : comp.methods)
        {
            std::map<std::string, std::string> method_scope = scope;
            std::set<std::string> mutable_vars;  // Track which variables are mutable
            
            // Initialize with component's mutable state variables
            for (const auto &var : comp.state)
            {
                if (var->is_mutable) {
                    mutable_vars.insert(var->name);
                }
            }
            // Initialize with component's mutable parameters
            for (const auto &param : comp.params)
            {
                if (param->is_mutable) {
                    mutable_vars.insert(param->name);
                }
            }
            
            for (const auto &param : method.params)
            {
                method_scope[param.name] = normalize_type(param.type);
                if (param.is_mutable) {
                    mutable_vars.insert(param.name);
                }
            }

            check_function_body(method, &comp, method_scope, mutable_vars, component_names, component_map);
        }
    }

    // Top-level functions: params and locals only
    for (const auto &fn : global_functions)
    {
        g_ctx_module = fn->module_name;
        g_ctx_file = fn->source_file;
        ErrorHandler::current_file = fn->source_file;
        g_ctx_component = nullptr;
        g_ctx_test = !fn->test_name.empty();

        for (const auto &stmt : fn->body)
            validate_variant_binding_types(stmt.get());
        check_duplicate_locals(*fn);
        check_free_function_names(*fn, component_names);

        std::map<std::string, std::string> fn_scope;
        std::set<std::string> mutable_vars;
        for (const auto &param : fn->params)
        {
            fn_scope[param.name] = normalize_type(param.type);
            if (param.is_mutable)
                mutable_vars.insert(param.name);
        }
        check_function_body(*fn, nullptr, fn_scope, mutable_vars, component_names, component_map);
    }

    g_ctx_module.clear();
    g_ctx_file.clear();
    ErrorHandler::current_file.clear();
    g_ctx_component = nullptr;
    g_ctx_test = false;
    g_file_imports = nullptr;
}

void validate_mutability(const std::vector<Component> &components)
{
    for (const auto &comp : components)
    {
        // Build set of mutable state variables
        std::set<std::string> mutable_vars;
        for (const auto &var : comp.state)
        {
            if (var->is_mutable)
            {
                mutable_vars.insert(var->name);
            }
        }
        for (const auto &param : comp.params)
        {
            if (param->is_mutable)
            {
                mutable_vars.insert(param->name);
            }
        }

        // Check all methods for modifications to non-mutable variables
        for (const auto &method : comp.methods)
        {
            std::set<std::string> modified_vars;
            method.collect_modifications(modified_vars);

            for (const auto &var_name : modified_vars)
            {
                // Check if this variable exists in state and is not mutable
                bool is_known_var = false;
                bool is_mutable = false;
                bool is_param = false;

                for (const auto &var : comp.state)
                {
                    if (var->name == var_name)
                    {
                        is_known_var = true;
                        is_mutable = var->is_mutable;
                        break;
                    }
                }

                if (!is_known_var)
                {
                    for (const auto &param : comp.params)
                    {
                        if (param->name == var_name)
                        {
                            is_known_var = true;
                            is_param = true;
                            is_mutable = param->is_mutable;
                            break;
                        }
                    }
                }

                if (is_known_var && !is_mutable)
                {
                    if (is_param)
                    {
                        throw std::runtime_error("Cannot modify parameter '" + var_name + "' in component '" + comp.name +
                                                 "': parameter is not mutable. Add 'mut' keyword to parameter declaration: mut " + var_name);
                    }
                    else
                    {
                        throw std::runtime_error("Cannot modify '" + var_name + "' in component '" + comp.name +
                                                 "': variable is not mutable. Add 'mut' keyword to make it mutable: mut " + var_name);
                    }
                }
            }
        }
    }
}

void validate_view_hierarchy(const std::vector<Component> &components,
                             const std::vector<std::unique_ptr<FunctionDef>> &functions,
                             const std::map<std::string, std::set<std::string>> &file_imports)
{
    // module functions can be called from a view too: Ink::presetOf(ink)
    g_free_functions.clear();
    for (const auto &fn : functions)
        g_free_functions.push_back(fn.get());
    g_file_imports = &file_imports;

    // Map from qualified name (Module_Name or just Name) to component
    std::map<std::string, const Component *> component_map;
    // Also map from just name to all matching components (for ambiguity detection)
    std::multimap<std::string, const Component *> component_by_name;
    for (const auto &comp : components)
    {
        std::string qname = comp.module_name.empty() ? comp.name : comp.module_name + "_" + comp.name;
        component_map[qname] = &comp;
        component_by_name.insert({comp.name, &comp});
    }

    // Build scope for a component (params + state + methods)
    // Methods are stored as "method(param_types):return_type" for validation
    auto build_scope = [&](const Component *comp) -> std::map<std::string, std::string>
    {
        std::map<std::string, std::string> scope;
        for (const auto &param : comp->params)
        {
            scope[param->name] = normalize_type(param->type);
        }
        for (const auto &var : comp->state)
        {
            scope[var->name] = normalize_type(var->type);
        }
        // Methods are stored with their full signature for callback validation
        for (const auto &method : comp->methods)
        {
            std::string sig = "method(";
            for (size_t i = 0; i < method.params.size(); ++i)
            {
                if (i > 0)
                    sig += ",";
                sig += normalize_type(method.params[i].type);
            }
            sig += "):" + (method.return_type.empty() ? "void" : normalize_type(method.return_type));
            scope[method.name] = sig;
        }
        return scope;
    };

    std::function<void(ASTNode *, const Component *, std::map<std::string, std::string> &)> validate_node =
        [&](ASTNode *node, const Component *parent_comp, std::map<std::string, std::string> &scope)
    {
        if (!node)
            return;

        if (auto *comp_inst = dynamic_cast<ComponentInstantiation *>(node))
        {
            // Build the lookup key based on module prefix
            std::string lookup_key;
            if (!comp_inst->module_prefix.empty())
            {
                // Module prefix specified: look up by qualified name
                lookup_key = comp_inst->module_prefix + "_" + comp_inst->component_name;
            }
            else
            {
                // No module prefix: first try same module as parent, then default module
                std::string same_module_key = parent_comp->module_name.empty() 
                    ? comp_inst->component_name 
                    : parent_comp->module_name + "_" + comp_inst->component_name;
                if (component_map.count(same_module_key))
                {
                    lookup_key = same_module_key;
                    // Fill in the module name for code generation
                    comp_inst->module_prefix = parent_comp->module_name;
                }
                else
                {
                    // Try default module (no prefix)
                    lookup_key = comp_inst->component_name;
                }
            }

            auto it = component_map.find(lookup_key);
            if (it != component_map.end())
            {
                const Component *target_comp = it->second;

                // Check import visibility (no transitive imports)
                // Component is accessible if:
                // 1. It's in the same file as the parent component, OR
                // 2. It's directly imported by the parent component's file, OR  
                // 3. It's in the same NAMED module as the parent component (both have non-empty module_name)
                bool same_file = (parent_comp->source_file == target_comp->source_file);
                // Only consider "same module" if both have a non-empty module name
                // The default module (empty module_name) still requires explicit imports
                bool same_named_module = (!parent_comp->module_name.empty() && 
                                          parent_comp->module_name == target_comp->module_name);
                bool directly_imported = false;
                
                if (!file_imports.empty() && !same_file && !same_named_module)
                {
                    auto imports_it = file_imports.find(parent_comp->source_file);
                    if (imports_it != file_imports.end())
                    {
                        directly_imported = imports_it->second.count(target_comp->source_file) > 0;
                    }
                    
                    if (!directly_imported)
                    {
                        throw std::runtime_error(
                            "Component '" + comp_inst->component_name + "' is not directly imported at line " + 
                            std::to_string(comp_inst->line));
                    }
                }

                // Check module visibility and prefix requirements
                bool same_module = (parent_comp->module_name == target_comp->module_name);
                bool has_module_prefix = !comp_inst->module_prefix.empty();

                if (!same_module)
                {
                    // Different modules: require pub keyword
                    if (!target_comp->is_public)
                    {
                        std::string target_module = target_comp->module_name.empty() ? "(default)" : target_comp->module_name;
                        throw std::runtime_error(
                            "Component '" + comp_inst->component_name + "' in module '" + target_module + 
                            "' is not public. Add 'pub' keyword to make it importable: pub component " + comp_inst->component_name + 
                            " at line " + std::to_string(comp_inst->line));
                    }

                    // Different modules: require Module:: prefix
                    if (!has_module_prefix)
                    {
                        std::string target_module = target_comp->module_name.empty() ? "(default)" : target_comp->module_name;
                        throw std::runtime_error(
                            "Component '" + comp_inst->component_name + "' is from module '" + target_module + 
                            "'. Use '" + (target_comp->module_name.empty() ? "" : target_comp->module_name + "::") + 
                            comp_inst->component_name + "' at line " + std::to_string(comp_inst->line));
                    }

                    // Validate module prefix matches target's module
                    if (comp_inst->module_prefix != target_comp->module_name)
                    {
                        throw std::runtime_error(
                            "Component '" + comp_inst->component_name + "' is in module '" + 
                            (target_comp->module_name.empty() ? "(default)" : target_comp->module_name) + 
                            "', not '" + comp_inst->module_prefix + "' at line " + std::to_string(comp_inst->line));
                    }
                }
                else if (has_module_prefix)
                {
                    // Same module but used Module:: prefix - allowed but could warn
                    // For now, just validate the prefix is correct
                    if (comp_inst->module_prefix != target_comp->module_name)
                    {
                        throw std::runtime_error(
                            "Component '" + comp_inst->component_name + "' is in module '" + 
                            (target_comp->module_name.empty() ? "(default)" : target_comp->module_name) + 
                            "', not '" + comp_inst->module_prefix + "' at line " + std::to_string(comp_inst->line));
                    }
                }

                if (target_comp->render_roots.empty())
                {
                    throw std::runtime_error("Component '" + comp_inst->component_name + "' is used in a view but has no view definition (logic-only component) at line " + std::to_string(comp_inst->line));
                }

                // Validate reference params
                std::set<std::string> passed_param_names;

                for (auto &passed_prop : comp_inst->props)
                {
                    passed_param_names.insert(passed_prop.name);
                    // Find the param declaration in the target component
                    bool param_found = false;
                    for (const auto &declared_param : target_comp->params)
                    {
                        if (declared_param->name == passed_prop.name)
                        {
                            param_found = true;
                            passed_prop.is_mutable_def = declared_param->is_mutable;
                            passed_prop.is_callback = declared_param->is_callback;
                            passed_prop.callback_param_types = declared_param->callback_param_types;
                            if (declared_param->is_reference && !passed_prop.is_reference)
                            {
                                throw std::runtime_error(
                                    "Parameter '" + passed_prop.name + "' in component '" + comp_inst->component_name +
                                    "' expects a reference. Use '&" + passed_prop.name + "={...}' syntax at line " +
                                    std::to_string(comp_inst->line));
                            }
                            if (!declared_param->is_reference && passed_prop.is_reference)
                            {
                                // Allow & syntax for function params (coi::function)
                                if (declared_param->type.find("coi::function") == 0 || declared_param->type.find("webcc::function") == 0)
                                {
                                    // OK - but also validate callback argument types
                                }
                                else
                                {
                                    throw std::runtime_error(
                                        "Parameter '" + passed_prop.name + "' in component '" + comp_inst->component_name +
                                        "' does not expect a reference. Remove '&' prefix at line " +
                                        std::to_string(comp_inst->line));
                                }
                            }

                            // Validate callback argument types
                            if (declared_param->is_callback && passed_prop.value)
                            {
                                // For callbacks that expect arguments:
                                // - Only allow identifier (handler reference): &onRemove={removeTodo}
                                // - Disallow any parentheses: &onRemove={removeTodo()} or &onRemove={removeTodo(arg)}
                                //   because args are provided at call site inside the component
                                // For no-argument callbacks:
                                // - Allow identifier or empty function call: &onclick={toggle} or &onclick={toggle()}
                                if (auto *func_call = dynamic_cast<FunctionCall *>(passed_prop.value.get()))
                                {
                                    if (!declared_param->callback_param_types.empty())
                                    {
                                        // Callback expects arguments but got parentheses - not allowed
                                        throw std::runtime_error(
                                            "Callback parameter '" + passed_prop.name + "' in component '" + comp_inst->component_name +
                                            "' expects " + std::to_string(declared_param->callback_param_types.size()) +
                                            " argument(s) provided by the component. Use '&" + passed_prop.name + 
                                            "={handler}' without parentheses at line " +
                                            std::to_string(comp_inst->line));
                                    }
                                    // No-argument callback with empty () is OK
                                }
                                // Identifier (no parentheses) is always allowed - args are provided at call site
                                // e.g., &onRemove={removeTodo} is valid, component calls onRemove(id) internally
                            }
                            // Validate regular (non-callback) prop types
                            else if (!declared_param->is_callback && passed_prop.value)
                            {
                                std::string passed_type = infer_expression_type(passed_prop.value.get(), scope);
                                std::string expected_type = normalize_type(declared_param->type);
                                aim_repeat(passed_prop.value.get(), expected_type);
                                if (passed_type != "unknown" && !is_compatible_type(passed_type, expected_type) && !literal_fits(passed_prop.value.get(), expected_type))
                                {
                                    throw std::runtime_error(
                                        "Parameter '" + passed_prop.name + "' in component '" + comp_inst->component_name +
                                        "' expects type '" + expected_type + "' but got '" + passed_type +
                                        "' at line " + std::to_string(comp_inst->line));
                                }
                            }
                            break;
                        }
                    }
                    if (!param_found)
                    {
                        // Check for case-insensitive match to provide helpful error
                        std::string suggestion;
                        for (const auto &declared_param : target_comp->params)
                        {
                            std::string lower_passed = passed_prop.name;
                            std::string lower_declared = declared_param->name;
                            std::transform(lower_passed.begin(), lower_passed.end(), lower_passed.begin(), ::tolower);
                            std::transform(lower_declared.begin(), lower_declared.end(), lower_declared.begin(), ::tolower);
                            if (lower_passed == lower_declared)
                            {
                                suggestion = "; did you mean '" + declared_param->name + "'?";
                                break;
                            }
                        }
                        throw std::runtime_error(
                            "Unknown parameter '" + passed_prop.name + "' for component '" + comp_inst->component_name +
                            "'" + suggestion + " at line " + std::to_string(comp_inst->line));
                    }
                }

                // a member built in code (mut Board board = Board(&page)) got its refs there; so did
                // one pulled out of an array or a loop variable (<for b in boxes><{b} />): the only
                // instance the view can't construct itself is a plain member without an initializer
                bool constructed = false;
                if (comp_inst->is_member_reference && parent_comp)
                {
                    constructed = true;
                    for (const auto &var : parent_comp->state)
                        if (var->name == comp_inst->member_name && !var->initializer && var->type.find("[]") == std::string::npos)
                            constructed = false;
                }
                // Check for missing required reference params
                for (const auto &declared_param : target_comp->params)
                {
                    if (!constructed && declared_param->is_reference && passed_param_names.find(declared_param->name) == passed_param_names.end())
                    {
                        throw std::runtime_error("Missing required reference parameter '&" + declared_param->name + "' for component '" + comp_inst->component_name + "' at line " + std::to_string(comp_inst->line));
                    }
                    // Note: Callbacks without defaults are optional - they may not always be needed
                    // (e.g., Button can use href without onclick)
                }
            }
        }
        else if (auto *el = dynamic_cast<HTMLElement *>(node))
        {
            // Validate attribute types
            for (const auto &attr : el->attributes)
            {
                // Check if this is an event handler (starts with "on")
                bool is_event_handler = attr.name.size() > 2 && attr.name[0] == 'o' && attr.name[1] == 'n';

                // pointerflags={...}
                const auto &view_options = DefSchema::instance().view_option_attrs();
                if (auto opt = view_options.find(attr.name); opt != view_options.end())
                {
                    std::string t = normalize_type(infer_expression_type(attr.value.get(), scope));
                    if (t != "unknown" && !is_compatible_type(t, normalize_type(opt->second)))
                        throw std::runtime_error("'" + attr.name + "' takes a " + opt->second + ", got '" + t + "' at line " +
                                                 std::to_string(el->line));
                    continue;
                }

                // webcc event attributes
                const ViewEventAttr *view_event = DefSchema::instance().find_view_event_attr(attr.name);
                if (is_event_handler && !view_event && attr.name != "onclick" && attr.name != "oninput" &&
                    attr.name != "onchange" && attr.name != "onkeydown")
                {
                    std::string known = "onclick, oninput, onchange, onkeydown";
                    for (const auto &v : DefSchema::instance().view_event_attrs())
                        known += ", " + v.attr;
                    throw std::runtime_error("Unknown event attribute '" + attr.name + "' (available: " + known + ") at line " +
                                             std::to_string(el->line));
                }
                if (view_event)
                {
                    if (auto *id = dynamic_cast<Identifier *>(attr.value.get()))
                    {
                        const FunctionDef *handler = nullptr;
                        if (parent_comp)
                            for (const auto &m : parent_comp->methods)
                                if (m.name == id->name)
                                    handler = &m;
                        if (!handler)
                            throw std::runtime_error("'" + attr.name + "' handler '" + id->name +
                                                     "' must be a method of this component at line " + std::to_string(el->line));
                        const MethodDef *ev = view_event->method;
                        if (!ev->params.empty())
                        {
                            std::string err = check_handler_signature(*handler, ev->params[0], attr.name, attr.name,
                                                                      SchemaEventSpec::parse(ev->mapping_value).pod);
                            if (!err.empty())
                                throw std::runtime_error(err + " at line " + std::to_string(el->line));
                        }
                        // returning bool says whether the browser's own action is cancelled
                        if (handler->return_type == "bool" && !SchemaEventSpec::parse(ev->mapping_value).cancel)
                            throw std::runtime_error("'" + attr.name + "' handler '" + id->name +
                                                     "' returns bool, but this event can't be cancelled; make it return nothing at line " +
                                                     std::to_string(el->line));
                    }
                    continue;
                }

                if (is_event_handler)
                {
                    // a handler that isn't there would only fail in the generated C++
                    {
                        std::string name;
                        if (auto *func = dynamic_cast<FunctionCall *>(attr.value.get()))
                            name = func->name;
                        else if (auto *id = dynamic_cast<Identifier *>(attr.value.get()))
                            name = id->name;
                        if (!name.empty() && name.find('.') == std::string::npos && name.find(':') == std::string::npos && !scope.count(name))
                            throw std::runtime_error("'" + attr.name + "' handler '" + name + "' isn't a method of " +
                                                     (parent_comp ? parent_comp->name : std::string("this component")) + " at line " + std::to_string(el->line));
                    }
                    // Validate event handler parameter types
                    // oninput/onchange pass a string, onkeydown passes an int (keycode)
                    if (attr.name == "oninput" || attr.name == "onchange" || attr.name == "onkeydown")
                    {
                        std::string handler_name;
                        if (auto *func = dynamic_cast<FunctionCall *>(attr.value.get()))
                            handler_name = func->name;
                        else if (auto *id = dynamic_cast<Identifier *>(attr.value.get()))
                            handler_name = id->name;
                        
                        // written as a call, f(i): those arguments first, the value last
                        auto *call = dynamic_cast<FunctionCall *>(attr.value.get());
                        size_t bound = call ? call->args.size() : 0;
                        if (call)
                            for (auto &a : call->args)
                                infer_expression_type(a.value.get(), scope);
                        if (!handler_name.empty() && scope.count(handler_name))
                        {
                            std::string sig = scope.at(handler_name);
                            // sig format: "method(param_types):return_type"
                            if (sig.starts_with("method(") && sig.find("):") != std::string::npos)
                            {
                                std::string params = sig.substr(7, sig.find("):") - 7);
                                std::string expected_type = (attr.name == "onkeydown") ? "int32" : "string";
                                std::vector<std::string> types;
                                for (size_t s = 0, e; !params.empty() && s <= params.size(); s = e + 1)
                                {
                                    e = params.find(',', s);
                                    if (e == std::string::npos) e = params.size();
                                    types.push_back(params.substr(s, e - s));
                                }
                                std::string what = bound == 0 ? "1 " + expected_type + " parameter" :
                                    std::to_string(bound + 1) + " parameters: the " + std::to_string(bound) + " given here, then the " + expected_type;
                                if (types.size() != bound + 1)
                                    throw std::runtime_error("Event '" + attr.name + "' handler '" + handler_name + "' needs " + what + " at line " + std::to_string(el->line));
                                if (!is_compatible_type(expected_type, normalize_type(types.back())))
                                    throw std::runtime_error("Event '" + attr.name + "' handler '" + handler_name +
                                        "' takes the " + expected_type + " last, not '" + types.back() + "' at line " + std::to_string(el->line));
                            }
                        }
                    }
                }
                else
                {
                    // quoted attrs take ${w}, not {w}
                    if (auto *str = dynamic_cast<StringLiteral *>(attr.value.get()))
                    {
                        const std::string &v = str->value;
                        for (size_t i = 0; i < v.size(); i++)
                        {
                            if (v[i] != '{' || (i > 0 && (v[i - 1] == '$' || v[i - 1] == '\\')))
                                continue;
                            size_t close = v.find('}', i);
                            if (close == std::string::npos || close == i + 1)
                                continue;
                            std::string inner = v.substr(i + 1, close - i - 1);
                            bool looks_like_expr = std::isalpha((unsigned char)inner[0]) || inner[0] == '_';
                            if (!looks_like_expr)
                                continue;
                            throw std::runtime_error("Attribute '" + attr.name + "' has '{" + inner + "}', which stays text: use '${" + inner +
                                                     "}' for a value inside a quoted attribute at line " + std::to_string(el->line));
                        }
                    }
                    // Non-event attributes must be strings
                    std::string attr_type = normalize_type(infer_expression_type(attr.value.get(), scope));
                    if (attr_type != "string" && attr_type != "unknown")
                    {
                        // only "${...}" makes a value text; {n}, 5 or a lone disabled stay what they are
                        std::string fix;
                        if (!attr.braced.empty())
                            fix = "\"${" + attr.braced + "}\"";
                        else if (dynamic_cast<BoolLiteral *>(attr.value.get()))
                            fix = "\"true\"";
                        else
                            fix = "\"" + attr.value->to_webcc() + "\"";
                        throw std::runtime_error("Attribute '" + attr.name + "' takes a string, got '" + display_type_name(attr_type) +
                                                 "': write " + attr.name + "=" + fix + " at line " + std::to_string(attr.line ? attr.line : el->line));
                    }
                }
            }
            
            for (const auto &child : el->children)
            {
                validate_node(child.get(), parent_comp, scope);
            }
        }
        else if (auto *viewIf = dynamic_cast<ViewIfStatement *>(node))
        {
            for (const auto &child : viewIf->then_children)
            {
                validate_node(child.get(), parent_comp, scope);
            }
            for (const auto &child : viewIf->else_children)
            {
                validate_node(child.get(), parent_comp, scope);
            }
        }
        else if (auto *viewFor = dynamic_cast<ViewForRangeStatement *>(node))
        {
            // Add loop variable to scope
            std::map<std::string, std::string> loop_scope = scope;
            loop_scope[viewFor->var_name] = "int32"; // Range loops always use int32
            for (const auto &child : viewFor->children)
            {
                validate_node(child.get(), parent_comp, loop_scope);
            }
        }
        else if (auto *viewForEach = dynamic_cast<ViewForEachStatement *>(node))
        {
            // Add loop variable to scope with inferred type from iterable
            std::map<std::string, std::string> loop_scope = scope;
            std::string iterable_type = infer_expression_type(viewForEach->iterable.get(), scope);
            
            // Check if it's a map type - loop var is the key type
            auto [map_value_type, map_key_type] = extract_map_types(iterable_type);
            if (!map_value_type.empty())
            {
                loop_scope[viewForEach->var_name] = normalize_type(map_key_type);
            }
            else if (iterable_type.ends_with("[]"))
            {
                loop_scope[viewForEach->var_name] = iterable_type.substr(0, iterable_type.size() - 2);
                // the loop indexes it, which a bare brace list can't take
                if (auto *lit = dynamic_cast<ArrayLiteral *>(viewForEach->iterable.get()))
                {
                    if (lit->element_type.empty()) lit->element_type = loop_scope[viewForEach->var_name];
                    lit->named = true;
                }
            }
            else
            {
                loop_scope[viewForEach->var_name] = "unknown";
            }
            for (const auto &child : viewForEach->children)
            {
                validate_node(child.get(), parent_comp, loop_scope);
            }
        }
    };

    for (const auto &comp : components)
    {
        g_ctx_module = comp.module_name;
        g_ctx_file = comp.source_file;
        ErrorHandler::current_file = comp.source_file;
        g_ctx_component = &comp;
        std::map<std::string, std::string> scope = build_scope(&comp);
        for (const auto &root : comp.render_roots)
        {
            validate_node(root.get(), &comp, scope);
        }
    }

    // Validate router/route relationship
    std::function<bool(ASTNode *)> has_route_placeholder = [&](ASTNode *node) -> bool
    {
        if (!node)
            return false;
        if (dynamic_cast<RoutePlaceholder *>(node))
            return true;
        if (auto *el = dynamic_cast<HTMLElement *>(node))
        {
            for (const auto &child : el->children)
            {
                if (has_route_placeholder(child.get()))
                    return true;
            }
        }
        else if (auto *viewIf = dynamic_cast<ViewIfStatement *>(node))
        {
            for (const auto &child : viewIf->then_children)
                if (has_route_placeholder(child.get()))
                    return true;
            for (const auto &child : viewIf->else_children)
                if (has_route_placeholder(child.get()))
                    return true;
        }
        else if (auto *viewFor = dynamic_cast<ViewForRangeStatement *>(node))
        {
            for (const auto &child : viewFor->children)
                if (has_route_placeholder(child.get()))
                    return true;
        }
        else if (auto *viewForEach = dynamic_cast<ViewForEachStatement *>(node))
        {
            for (const auto &child : viewForEach->children)
                if (has_route_placeholder(child.get()))
                    return true;
        }
        return false;
    };

    for (const auto &comp : components)
    {
        bool has_router_block = comp.router != nullptr;
        bool has_route_in_view = false;
        
        for (const auto &root : comp.render_roots)
        {
            if (has_route_placeholder(root.get()))
            {
                has_route_in_view = true;
                break;
            }
        }

        if (has_router_block && !has_route_in_view)
        {
            throw std::runtime_error("Component '" + comp.name + "' has a router block but no <route /> placeholder in its view. Add <route /> where the routed component should be rendered at line " + std::to_string(comp.router->line));
        }

        if (has_route_in_view && !has_router_block)
        {
            throw std::runtime_error("Component '" + comp.name + "' has <route /> but no router block. Add a router block to define routes");
        }

        // Validate that route components exist and their arguments match parameters
        if (has_router_block)
        {
            for (auto &route : comp.router->routes)
            {
                // Routes use simple names - look up in same module first, then default
                std::string lookup_key;
                std::string same_module_key = comp.module_name.empty() 
                    ? route.component_name 
                    : comp.module_name + "_" + route.component_name;
                if (component_map.count(same_module_key))
                {
                    lookup_key = same_module_key;
                }
                else
                {
                    lookup_key = route.component_name;
                }

                auto it = component_map.find(lookup_key);
                if (it == component_map.end())
                {
                    throw std::runtime_error("Route '" + route.path + "' references unknown component '" + route.component_name + "' at line " + std::to_string(route.line));
                }

                const Component *target_comp = it->second;
                
                // Fill in the module name for code generation
                route.module_name = target_comp->module_name;

                // Check module visibility for routed components
                if (comp.module_name != target_comp->module_name)
                {
                    if (!target_comp->is_public)
                    {
                        throw std::runtime_error(
                            "Route '" + route.path + "' references component '" + route.component_name + 
                            "' which is not public. Add 'pub' keyword to make it importable: pub component " + 
                            route.component_name + " at line " + std::to_string(route.line));
                    }
                }

                // Validate path params + explicit args, and record how to fill
                // the target component's constructor for codegen.
                std::string error = validate_route(
                    route,
                    target_comp->params,
                    route.component_name,
                    route.line
                );
                if (!error.empty())
                {
                    throw std::runtime_error(error);
                }
            }
        }
    }
    g_ctx_module.clear();
    g_ctx_file.clear();
    g_ctx_component = nullptr;
    g_file_imports = nullptr;
}

void validate_type_imports(const std::vector<Component> &components,
                           const std::vector<std::unique_ptr<EnumDef>> &global_enums,
                           const std::vector<std::unique_ptr<DataDef>> &global_data,
                           const std::map<std::string, std::set<std::string>> &file_imports)
{
    if (file_imports.empty()) return;  // No import tracking, skip validation
    
    // Build maps from type name to the files that define one by that name: two modules, or a
    // module and a file outside any, may each have their own
    std::map<std::string, std::vector<std::string>> data_source_files;  // type name -> source files
    std::map<std::string, std::vector<std::string>> enum_source_files;  // enum name -> source files
    
    for (const auto &d : global_data)
    {
        data_source_files[d->name].push_back(d->source_file);
    }
    for (const auto &e : global_enums)
    {
        enum_source_files[e->name].push_back(e->source_file);
    }
    
    // Helper to check if a type is accessible from a given source file: one of the types by that
    // name is in the file or in one it imports
    auto is_type_accessible = [&](const std::string& type_name, const std::string& user_file,
                                  const std::vector<std::string>& type_source_files) -> bool {
        auto it = file_imports.find(user_file);
        for (const auto &type_source_file : type_source_files)
        {
            // Same file - always accessible
            if (user_file == type_source_file) return true;
            // platform enums have no source file
            if (type_source_file.empty()) return true;
            // Directly imported
            if (it != file_imports.end() && it->second.count(type_source_file) > 0) return true;
        }
        return false;
    };
    
    // Check types used in each component
    for (const auto &comp : components)
    {
        ErrorHandler::current_file = comp.source_file;
        // Check parameter types
        for (const auto &param : comp.params)
        {
            std::string base_type = extract_base_type(param->type);
            
            // Check if it's a global data type
            if (auto it = data_source_files.find(base_type); it != data_source_files.end())
            {
                if (!is_type_accessible(base_type, comp.source_file, it->second))
                {
                    ErrorHandler::type_error(
                        "Type '" + base_type + "' is not directly imported in component '" + comp.name +
                        "' (parameter '" + param->name + "')",
                        param->line);
                    exit(1);
                }
            }
            
            // Check if it's a global enum
            if (auto it = enum_source_files.find(base_type); it != enum_source_files.end())
            {
                if (!is_type_accessible(base_type, comp.source_file, it->second))
                {
                    ErrorHandler::type_error(
                        "Enum '" + base_type + "' is not directly imported in component '" + comp.name +
                        "' (parameter '" + param->name + "')",
                        param->line);
                    exit(1);
                }
            }
        }
        
        // Check state variable types
        for (const auto &state : comp.state)
        {
            std::string base_type = extract_base_type(state->type);
            
            if (auto it = data_source_files.find(base_type); it != data_source_files.end())
            {
                if (!is_type_accessible(base_type, comp.source_file, it->second))
                {
                    ErrorHandler::type_error(
                        "Type '" + base_type + "' is not directly imported in component '" + comp.name +
                        "' (state variable '" + state->name + "')",
                        state->line);
                    exit(1);
                }
            }
            
            if (auto it = enum_source_files.find(base_type); it != enum_source_files.end())
            {
                if (!is_type_accessible(base_type, comp.source_file, it->second))
                {
                    ErrorHandler::type_error(
                        "Enum '" + base_type + "' is not directly imported in component '" + comp.name +
                        "' (state variable '" + state->name + "')",
                        state->line);
                    exit(1);
                }
            }
        }
    }
}
