// Generates .coi definition files for the coi compiler
// Reads webcc's schema.wcc.bin binary cache and produces defs/*.d.coi files
// These are the source of truth for type information, method mappings, etc.

#include <iostream>
#include <fstream>
#include <sstream>
#include <set>
#include <map>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <cctype>

// Include webcc's schema definitions (for types and load_defs_binary)
#include "../../deps/webcc/src/cli/schema.h"

// Whitelist of functions and intrinsics exposed to Coi users
//   name +events              - optional callback per event of the returned handle
//   name +events(A, B)        - only the listed events
//   name +listen(A, B) p=v    - turns on view attributes for A, B; p=v sets a param
//   name +listen(A) +cancel   - the listener cancels the browser's action when the handler says so
//                               (webcc's prevent_default during the update), so a handler may return bool
//   @cleanup("ns::func")      - run on owned members on destroy
//   @cleanup_then("NAME")     - the event that still comes after that cleanup (a socket's CLOSE):
//                               its callback stays when the cleanup is called by hand
// Loaded from src/tools/schema_whitelist.def at runtime
//
// Format:
//   function_name              - Regular webcc function (auto-generates @map)
//   // comment                 - Comment (preserved if followed by @intrinsic/@inline)
//   @intrinsic("x") def ...    - Raw definition line (emitted as-is)
//   @inline("x") def ...       - Raw definition line (emitted as-is)

static std::set<std::string> WHITELISTED_FUNCTIONS;

// Intrinsic definitions by namespace - stores raw lines to emit (with preceding comments)
static std::map<std::string, std::vector<std::string>> INTRINSIC_DEFS;
static std::map<std::string, std::vector<std::string>> TYPE_ANNOTATIONS; // [section] -> lines before `type X`
static std::map<std::string, std::vector<std::string>> FACTORY_EVENTS; // ns::func -> event names (empty = all)
struct ListenEntry
{
    std::vector<std::string> events;              // event names it turns on
    std::map<std::string, std::string> overrides; // param -> value Coi passes
    bool cancel = false;                          // +cancel
};
static std::map<std::string, ListenEntry> LISTENS; // ns::func -> events it turns on

// Load whitelist from src/tools/schema_whitelist.def
bool load_whitelist(const std::string &path)
{
    std::ifstream file(path);
    if (!file)
    {
        return false;
    }

    std::string current_ns;
    std::string line;
    std::vector<std::string> pending_comments; // Comments waiting for an @intrinsic/@inline

    while (std::getline(file, line))
    {
        // Trim whitespace
        size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos)
        {
            pending_comments.clear(); // Empty line clears pending comments
            continue;
        }
        size_t end = line.find_last_not_of(" \t\r\n");
        line = line.substr(start, end - start + 1);

        // Skip empty lines
        if (line.empty())
        {
            pending_comments.clear();
            continue;
        }

        // Check for namespace header [namespace]
        if (line[0] == '[' && line.back() == ']')
        {
            current_ns = line.substr(1, line.size() - 2);
            pending_comments.clear();
            continue;
        }

        // Comments starting with // - accumulate for potential @intrinsic/@inline
        if (line.rfind("//", 0) == 0)
        {
            pending_comments.push_back(line);
            continue;
        }

        // Skip # comments (not preserved)
        if (line[0] == '#')
        {
            continue;
        }

        if (!current_ns.empty())
        {
            // Type annotations go before `type X`, not inside it
            if (line.rfind("@cleanup", 0) == 0)
            {
                TYPE_ANNOTATIONS[current_ns].push_back(line);
                pending_comments.clear();
            }
            // Check if it's an intrinsic/inline definition (@intrinsic or @inline)
            else if (line[0] == '@')
            {
                // Add pending comments first
                for (const auto &comment : pending_comments)
                {
                    INTRINSIC_DEFS[current_ns].push_back(comment);
                }
                pending_comments.clear();
                // Add the intrinsic definition itself
                INTRINSIC_DEFS[current_ns].push_back(line);
            }
            else if (std::isupper((unsigned char)current_ns[0]))
            {
                std::cerr << "[Coi] Error: [" << current_ns << "] is a type section, it only takes @intrinsic/@inline lines: " << line << std::endl;
                return false;
            }
            else
            {
                // Function name, then modifiers: +events, +events(A, B), +listen(A, B), +cancel, p=v
                std::istringstream ls(line);
                std::string fn, word;
                ls >> fn;
                std::string key = current_ns + "::" + fn;
                std::string rest;
                std::getline(ls, rest);
                auto list_of = [](const std::string &s) {
                    std::vector<std::string> names;
                    std::string cur;
                    for (char c : s)
                    {
                        if (c == ',' || c == ' ') { if (!cur.empty()) names.push_back(cur); cur.clear(); }
                        else cur += c;
                    }
                    if (!cur.empty()) names.push_back(cur);
                    return names;
                };
                size_t pos = 0;
                while (pos < rest.size())
                {
                    while (pos < rest.size() && rest[pos] == ' ') pos++;
                    if (pos >= rest.size()) break;
                    size_t end = rest.find(' ', pos);
                    size_t paren = rest.find('(', pos);
                    if (paren != std::string::npos && (end == std::string::npos || paren < end))
                        end = rest.find(')', paren) + 1; // a (...) list may hold spaces
                    std::string mod = rest.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                    pos = end == std::string::npos ? rest.size() : end;
                    size_t open = mod.find('(');
                    std::string args = open == std::string::npos ? "" : mod.substr(open + 1, mod.size() - open - 2);
                    if (mod.rfind("+events", 0) == 0)
                        FACTORY_EVENTS[key] = list_of(args); // empty = every event
                    else if (mod == "+cancel")
                        LISTENS[key].cancel = true;
                    else if (mod.rfind("+listen", 0) == 0)
                        LISTENS[key].events = list_of(args);
                    else if (mod.find('=') != std::string::npos)
                        LISTENS[key].overrides[mod.substr(0, mod.find('='))] = mod.substr(mod.find('=') + 1);
                    else
                    {
                        std::cerr << "[Coi] Error: unknown whitelist modifier '" << mod << "' on " << key << std::endl;
                        return false;
                    }
                }
                WHITELISTED_FUNCTIONS.insert(key);
                pending_comments.clear();
            }
        }
    }

    return true;
}

std::string to_coi_type(const std::string &type, const std::string &handle_type, const std::string &enum_type = "");
std::string handle_namespace(const webcc::SchemaDefs &defs, const std::string &handle_type);

// MESSAGE -> Message, PAGE_HIDE -> PageHide (webcc's struct naming, minus "Event")
std::string to_pascal_case(const std::string &upper_snake)
{
    std::string out;
    bool upper = true;
    for (char c : upper_snake)
    {
        if (c == '_') { upper = true; continue; }
        out += upper ? (char)std::toupper((unsigned char)c) : (char)std::tolower((unsigned char)c);
        upper = false;
    }
    return out;
}

// Namespace whose commands create or act on a handle type (Blob -> blob)
std::string handle_namespace(const webcc::SchemaDefs &defs, const std::string &handle_type)
{
    for (const auto &c : defs.commands)
        if (c.return_handle_type == handle_type)
            return c.ns;
    for (const auto &c : defs.commands)
        if (!c.params.empty() && c.params[0].handle_type == handle_type)
            return c.ns;
    return "";
}

// events Coi can bind on a handle type
// skips the dom events the view handles itself
std::vector<const webcc::SchemaEvent *> bindable_events(const webcc::SchemaDefs &defs, const std::string &handle_type)
{
    std::vector<const webcc::SchemaEvent *> out;
    std::string ns = handle_namespace(defs, handle_type);
    for (const auto &e : defs.events)
    {
        if (e.params.empty() || e.params[0].type != "handle" || e.params[0].handle_type != handle_type)
            continue;
        if (e.ns != ns)
            continue;
        if (e.ns == "dom" && (e.name == "CLICK" || e.name == "INPUT" || e.name == "CHANGE" || e.name == "KEYDOWN"))
            continue;
        out.push_back(&e);
    }
    return out;
}

// "def callback(string, int32): void"
// first field is a handle of its own namespace, else page-wide
bool is_handle_event(const webcc::SchemaDefs &defs, const webcc::SchemaEvent &e)
{
    return !e.params.empty() && e.params[0].type == "handle" && !e.params[0].handle_type.empty() &&
           handle_namespace(defs, e.params[0].handle_type) == e.ns;
}

size_t first_field(const webcc::SchemaDefs &defs, const webcc::SchemaEvent &e)
{
    return is_handle_event(defs, e) ? 1 : 0;
}

std::string event_callback_type(const webcc::SchemaDefs &defs, const webcc::SchemaEvent &e, const std::string &name)
{
    std::string out = "def " + name;
    size_t first = first_field(defs, e);
    if (e.params.size() > first)
    {
        out += "(";
        for (size_t i = first; i < e.params.size(); i++)
        {
            if (i > first) out += ", ";
            out += to_coi_type(e.params[i].type, e.params[i].handle_type, e.params[i].enum_type);
        }
        out += ")";
    }
    return out + ": void";
}

// Trailing ", def onX(...): void = void" params for a "+events" function
std::string factory_event_params(const webcc::SchemaDefs &defs, const webcc::SchemaCommand &cmd)
{
    auto it = FACTORY_EVENTS.find(cmd.ns + "::" + cmd.func_name);
    if (it == FACTORY_EVENTS.end() || cmd.return_handle_type.empty())
        return "";
    std::string out;
    for (const auto *e : bindable_events(defs, cmd.return_handle_type))
    {
        if (!it->second.empty() && std::find(it->second.begin(), it->second.end(), e->name) == it->second.end())
            continue;
        out += ", " + event_callback_type(defs, *e, "on" + to_pascal_case(e->name)) + " = void";
    }
    return out;
}

// Parameters from index `start` on, with defaults and the "+events" callbacks
void emit_param_list(std::ostream &out, const webcc::SchemaDefs &defs, const webcc::SchemaCommand &cmd, size_t start)
{
    std::string list;
    for (size_t i = start; i < cmd.params.size(); ++i)
    {
        const auto &p = cmd.params[i];
        if (!list.empty()) list += ", ";
        list += to_coi_type(p.type, p.handle_type, p.enum_type) + " " + (p.name.empty() ? "arg" : p.name);
        if (!p.default_value.empty()) list += " = " + p.default_value;
    }
    std::string events = factory_event_params(defs, cmd);
    if (list.empty() && events.rfind(", ", 0) == 0) events = events.substr(2);
    out << list << events;
}

// enum and flags groups of a namespace
void emit_groups(std::ostream &out, const webcc::SchemaDefs &defs, const std::string &ns)
{
    for (const auto &g : defs.groups)
    {
        if (g.ns != ns)
            continue;
        std::string cpp = "webcc::" + g.ns + "::" + g.name;
        if (!g.flags)
        {
            out << "// " << g.name << " (choices)\n";
            out << "@enum(\"" << cpp << "\")\n";
            out << "type " << g.name << " {\n";
            for (size_t i = 0; i < g.values.size(); i++)
                out << "    " << to_pascal_case(g.values[i].first) << (i + 1 < g.values.size() ? "," : "") << "\n";
            out << "}\n\n";
        }
        else
        {
            out << "// " << g.name << " (flags, combine with |)\n";
            out << "@flags(\"" << cpp << "\")\n";
            out << "@alias(\"" << g.wire << "\")\n";
            out << "type " << g.name << " {\n";
            for (const auto &[name, value] : g.values)
            {
                out << "    @inline(\"(" << value << ")\")\n";
                out << "    shared " << g.wire << " " << to_pascal_case(name) << ";\n";
            }
            out << "}\n\n";
        }
    }
}

// pointer_id -> pointerId
std::string field_camel(const std::string &snake)
{
    std::string out;
    bool upper = false;
    for (char c : snake)
    {
        if (c == '_') { upper = true; continue; }
        out += upper ? (char)std::toupper((unsigned char)c) : c;
        upper = false;
    }
    return out;
}

// pod name for an event, "" if fewer than two fields or a handle field
bool event_gets_pod(const webcc::SchemaDefs &defs, const webcc::SchemaEvent &e)
{
    size_t first = first_field(defs, e);
    if (e.params.size() < first + 2)
        return false;
    for (size_t i = first; i < e.params.size(); i++)
        if (e.params[i].type == "handle")
            return false;
    return true;
}

std::string event_pod_name(const webcc::SchemaDefs &defs, const webcc::SchemaEvent &e)
{
    if (!event_gets_pod(defs, e))
        return "";
    for (const auto &other : defs.events)
        if (&other != &e && other.name == e.name && event_gets_pod(defs, other))
            return to_pascal_case(e.ns) + to_pascal_case(e.name) + "Event";
    return to_pascal_case(e.name) + "Event";
}

// Pods for the multi-field events of a namespace's handle types
void emit_event_pods(std::ostream &out, const webcc::SchemaDefs &defs, const std::set<std::string> &handle_types)
{
    std::set<std::string> done;
    for (const auto &handle_type : handle_types)
    {
        for (const auto *e : bindable_events(defs, handle_type))
        {
            std::string pod = event_pod_name(defs, *e);
            if (pod.empty() || !done.insert(pod).second)
                continue;
            out << "// " << e->ns << " " << e->name << " event fields\n";
            out << "@pod\n";
            out << "type " << pod << " {\n";
            for (size_t i = first_field(defs, *e); i < e->params.size(); i++)
                out << "    " << to_coi_type(e->params[i].type, e->params[i].handle_type, e->params[i].enum_type) << " "
                    << field_camel(e->params[i].name) << ";\n";
            out << "}\n\n";
        }
    }
}

// " listen:func(param:Type=value,...)" (and " cancel"), "" if nothing turns it on
std::string event_listen_token(const webcc::SchemaDefs &defs, const webcc::SchemaEvent &e)
{
    for (const auto &[key, entry] : LISTENS)
    {
        if (key.rfind(e.ns + "::", 0) != 0 || std::find(entry.events.begin(), entry.events.end(), e.name) == entry.events.end())
            continue;
        std::string fn = key.substr(e.ns.size() + 2);
        const webcc::SchemaCommand *cmd = nullptr;
        for (const auto &c : defs.commands)
            if (c.ns == e.ns && c.func_name == fn)
                cmd = &c;
        bool handle_event = is_handle_event(defs, e);
        if (!cmd || (handle_event && (cmd->params.empty() || cmd->params[0].handle_type != e.params[0].handle_type)))
        {
            std::cerr << "[Coi] Error: +listen on " << key << ": it must take the " << e.name << " event's handle first" << std::endl;
            exit(1);
        }
        std::string args;
        for (size_t i = handle_event ? 1 : 0; i < cmd->params.size(); i++)
        {
            const auto &p = cmd->params[i];
            auto ov = entry.overrides.find(p.name);
            std::string value = ov != entry.overrides.end() ? ov->second : p.default_value;
            if (value.empty())
            {
                std::cerr << "[Coi] Error: +listen on " << key << ": param '" << p.name << "' needs a value (p=v) or a schema default" << std::endl;
                exit(1);
            }
            args += (args.empty() ? "" : ",") + p.name + ":" + to_coi_type(p.type, p.handle_type, p.enum_type) + "=" + value;
        }
        for (const auto &[name, _] : entry.overrides)
        {
            bool found = false;
            for (const auto &p : cmd->params) found = found || p.name == name;
            if (!found)
            {
                std::cerr << "[Coi] Error: +listen on " << key << ": no param '" << name << "'" << std::endl;
                exit(1);
            }
        }
        return " listen:" + fn + "(" + args + ")" + (entry.cancel ? " cancel" : "");
    }
    return "";
}

// @event("ns::NAME key fields [last] [pod:P] [listen:f(...)] [cancel]"); key is "-" for a page-wide event
std::string event_annotation(const webcc::SchemaDefs &defs, const webcc::SchemaEvent &e)
{
    size_t first = first_field(defs, e);
    std::string fields;
    for (size_t i = first; i < e.params.size(); i++)
        fields += (i > first ? "," : "") + (e.params[i].name.empty() ? "arg" + std::to_string(i) : e.params[i].name);
    std::string pod = event_pod_name(defs, e);
    return "    @event(\"" + e.ns + "::" + e.name + " " + (first ? e.params[0].name : "-") + " " + (fields.empty() ? "-" : fields) +
           (e.last ? " last" : "") + (pod.empty() ? "" : " pod:" + pod) + event_listen_token(defs, e) + "\")\n";
}

// page-wide events turned on by +listen
std::vector<const webcc::SchemaEvent *> page_events(const webcc::SchemaDefs &defs, const std::string &ns)
{
    std::vector<const webcc::SchemaEvent *> out;
    for (const auto &e : defs.events)
        if (e.ns == ns && !is_handle_event(defs, e) && !event_listen_token(defs, e).empty())
            out.push_back(&e);
    return out;
}

void emit_page_event_methods(std::ostream &out, const webcc::SchemaDefs &defs, const std::string &ns)
{
    auto events = page_events(defs, ns);
    if (events.empty())
        return;
    out << "    // Page-wide events\n";
    for (const auto *e : events)
    {
        out << event_annotation(defs, *e);
        out << "    shared def on" << to_pascal_case(e->name) << "(" << event_callback_type(defs, *e, "callback") << "): void\n\n";
    }
}

// Callback methods for the events of a handle type
void emit_event_methods(std::ostream &out, const webcc::SchemaDefs &defs, const std::string &handle_type)
{
    auto events = bindable_events(defs, handle_type);
    if (events.empty())
        return;
    out << "    // Events\n";
    for (const auto *e : events)
    {
        out << event_annotation(defs, *e);
        out << "    def on" << to_pascal_case(e->name) << "(" << event_callback_type(defs, *e, "callback") << "): void\n\n";
    }
}

// Count total intrinsic definitions
size_t count_intrinsics()
{
    size_t count = 0;
    for (const auto &[ns, defs] : INTRINSIC_DEFS)
    {
        for (const auto &def : defs)
        {
            if (def[0] == '@')
                count++;
        }
    }
    return count;
}

// Convert snake_case to camelCase for Coi function names
std::string to_camel_case(const std::string &snake)
{
    std::string result;
    bool capitalize_next = false;
    for (char c : snake)
    {
        if (c == '_')
        {
            capitalize_next = true;
        }
        else
        {
            if (capitalize_next)
            {
                result += std::toupper(c);
                capitalize_next = false;
            }
            else
            {
                result += c;
            }
        }
    }
    return result;
}

// Convert webcc type to Coi type
std::string to_coi_type(const std::string &type, const std::string &handle_type, const std::string &enum_type)
{
    // Groups are Coi types named like the group (PointerPhase, Mods)
    if (!enum_type.empty())
        return enum_type.substr(enum_type.find("::") + 2);
    if (type == "handle" && !handle_type.empty())
    {
        return handle_type;
    }
    if (type == "int32")
        return "int32";
    if (type == "uint32")
        return "uint32";
    if (type == "uint8")
        return "uint8";
    if (type == "int64")
        return "int64";
    if (type == "uint64")
        return "uint64";
    if (type == "float32")
        return "float32";
    if (type == "float64")
        return "float64";
    if (type == "string")
        return "string";
    if (type == "bool")
        return "bool";
    if (type == "bytes")
        return "uint8[]"; // bytes_view in, vector<uint8_t> out
    if (type == "func_ptr")
        return "func"; // Special case
    return type;
}

int main()
{
    std::set<std::string> handles;
    std::map<std::string, std::string> type_to_ns; // Type name -> namespace (e.g., "DOMElement" -> "dom")

    // Force rebuild by touching this file
    std::cout << "[Coi] Regenerating schema..." << std::endl;

    // Load whitelist from src/tools/schema_whitelist.def
    std::string whitelist_path = "src/tools/schema_whitelist.def";
    if (!load_whitelist(whitelist_path))
    {
        std::cerr << "[Coi] Error: Cannot load " << whitelist_path << std::endl;
        std::cerr << "       This file defines which webcc functions are exposed to Coi." << std::endl;
        return 1;
    }
    std::cout << "[Coi] Loaded " << WHITELISTED_FUNCTIONS.size() << " functions, " 
              << count_intrinsics() << " intrinsics from " << whitelist_path << std::endl;

    // Load schema from binary cache (deps/webcc/schema.wcc.bin)
    std::string schema_path = "deps/webcc/schema.wcc.bin";
    webcc::SchemaDefs defs;
    if (!webcc::load_defs_binary(defs, schema_path))
    {
        std::cerr << "[Coi] Error: Cannot load " << schema_path << std::endl;
        std::cerr << "       Run './build.sh' in deps/webcc first to generate the schema cache." << std::endl;
        return 1;
    }
    std::cout << "[Coi] Loaded " << defs.commands.size() << " commands, " << defs.events.size() << " events from " << schema_path << std::endl;

    // Collect all handle types from commands and map them to namespaces
    for (const auto &c : defs.commands)
    {
        // Check return handle type
        if (!c.return_handle_type.empty())
        {
            handles.insert(c.return_handle_type);
            // Map handle type to namespace (first occurrence wins)
            if (type_to_ns.find(c.return_handle_type) == type_to_ns.end())
            {
                type_to_ns[c.return_handle_type] = c.ns;
            }
        }
        // Check param handle types - if first param is a handle, map it to this namespace
        for (size_t i = 0; i < c.params.size(); ++i)
        {
            const auto &p = c.params[i];
            if (!p.handle_type.empty())
            {
                handles.insert(p.handle_type);
                // First param handle type defines the receiver type for instance methods
                if (i == 0 && type_to_ns.find(p.handle_type) == type_to_ns.end())
                {
                    type_to_ns[p.handle_type] = c.ns;
                }
            }
        }
    }

    // Add utility/static-only namespaces as types (e.g., System -> system, Input -> input)
    // These are namespaces that have functions but NO associated handle types
    // Don't add for namespaces like "dom" which have DOMElement, "canvas" which has Canvas, etc.
    std::set<std::string> namespaces_with_funcs;
    std::set<std::string> namespaces_with_handles; // Namespaces that have handle types
    for (const auto &c : defs.commands)
    {
        namespaces_with_funcs.insert(c.ns);
        // If this command has handle types, mark the namespace as having handles
        if (!c.return_handle_type.empty())
        {
            namespaces_with_handles.insert(c.ns);
        }
        for (const auto &p : c.params)
        {
            if (!p.handle_type.empty())
            {
                namespaces_with_handles.insert(c.ns);
            }
        }
    }

    // Helper to capitalize first letter
    auto capitalize = [](const std::string &s) -> std::string
    {
        if (s.empty())
            return s;
        std::string result = s;
        result[0] = std::toupper(result[0]);
        return result;
    };

    // For utility-only namespaces (no handles), add capitalized name as a type
    // e.g., System -> system, Storage -> storage, Input -> input
    // But NOT Dom -> dom (because dom has DOMElement)
    for (const auto &ns : namespaces_with_funcs)
    {
        // Skip namespaces that have handle types - users must use the handle type name
        if (namespaces_with_handles.count(ns))
        {
            continue;
        }
        std::string type_name = capitalize(ns);
        if (type_to_ns.find(type_name) == type_to_ns.end())
        {
            type_to_ns[type_name] = ns;
        }
    }

    // Collect from events too
    for (const auto &e : defs.events)
    {
        for (const auto &p : e.params)
        {
            if (!p.handle_type.empty())
            {
                handles.insert(p.handle_type);
            }
        }
    }

    // Collect from inheritance
    for (const auto &[derived, base] : defs.handle_inheritance)
    {
        handles.insert(derived);
        handles.insert(base);
    }

    // =========================================================
    // Generate .coi definition files in /defs/web folder
    // =========================================================
    namespace fs = std::filesystem;

    // Create defs/web directory
    fs::create_directories("defs/web");

    // Group commands by namespace
    std::map<std::string, std::vector<const webcc::SchemaCommand *>> commands_by_ns;
    std::map<std::string, std::set<std::string>> handles_by_ns; // Track which handles belong to which namespace

    for (const auto &c : defs.commands)
    {
        // Track handle types for this namespace BEFORE exclusion check
        // This ensures namespaces with intrinsic-only types still get generated
        if (!c.return_handle_type.empty())
        {
            handles_by_ns[c.ns].insert(c.return_handle_type);
            // Ensure namespace exists in commands_by_ns even if all commands are excluded
            if (commands_by_ns.find(c.ns) == commands_by_ns.end())
            {
                commands_by_ns[c.ns] = {};
            }
        }

        // Skip functions NOT in the whitelist
        std::string qualified_name = c.ns + "::" + c.func_name;
        if (!WHITELISTED_FUNCTIONS.count(qualified_name))
        {
            continue;
        }
        // Skip functions with func_ptr params (not supported in Coi)
        bool has_func_ptr = false;
        for (const auto &p : c.params)
        {
            if (p.type == "func_ptr")
            {
                has_func_ptr = true;
                break;
            }
        }
        if (has_func_ptr)
            continue;

        commands_by_ns[c.ns].push_back(&c);
    }

    // Group commands by their "receiver" handle type (first param if it's a handle)
    // This lets us show methods on handle types properly
    struct MethodInfo
    {
        const webcc::SchemaCommand *cmd;
        std::string receiver_type; // Empty if standalone function
    };

    // Generate a .coi file for each namespace
    for (const auto &[ns, commands] : commands_by_ns)
    {
        std::string filename = "defs/web/" + ns + ".d.coi";
        std::ofstream out(filename);
        if (!out)
        {
            std::cerr << "[Coi] Error: Cannot create " << filename << std::endl;
            continue;
        }

        std::string header_file = "webcc/" + ns + ".h";
        std::string ns_type = capitalize(ns); // e.g., "storage" -> "Storage"

        out << "// GENERATED FILE - DO NOT EDIT\n";
        out << "// Coi definitions for " << ns << " namespace\n";
        out << "// Maps to: " << header_file << "\n";
        out << "\n";
        emit_groups(out, defs, ns);

        // Categorize functions:
        // 1. Methods on handle types (first param is handle)
        // 2. Static factories (returns handle matching namespace, e.g., Image.load)
        // 3. Namespace utilities (everything else -> Storage.clear, System.log)

        std::vector<const webcc::SchemaCommand *> static_factories;
        std::vector<const webcc::SchemaCommand *> namespace_utils;
        std::map<std::string, std::vector<const webcc::SchemaCommand *>> methods_by_handle;

        for (const auto *cmd : commands)
        {
            // factory from another namespace's handle, Image.fromBlob(blob)
            bool makes_own_from_foreign = !cmd->params.empty() && cmd->params[0].type == "handle" &&
                                          !cmd->return_handle_type.empty() &&
                                          handle_namespace(defs, cmd->return_handle_type) == ns &&
                                          handle_namespace(defs, cmd->params[0].handle_type) != ns;
            if (makes_own_from_foreign)
            {
                static_factories.push_back(cmd);
            }
            // Check if first param is a handle (making this an instance method)
            else if (!cmd->params.empty() && cmd->params[0].type == "handle" && !cmd->params[0].handle_type.empty())
            {
                methods_by_handle[cmd->params[0].handle_type].push_back(cmd);
            }
            // Check if it returns a handle that matches the namespace (static factory)
            else if (!cmd->return_handle_type.empty() &&
                     (cmd->return_handle_type == ns_type ||
                      std::tolower(cmd->return_handle_type[0]) == ns[0]))
            {
                static_factories.push_back(cmd);
            }
            // Everything else is a namespace utility
            else
            {
                namespace_utils.push_back(cmd);
            }
        }

        // Group static factories by return type
        std::map<std::string, std::vector<const webcc::SchemaCommand *>> factories_by_type;
        for (const auto *cmd : static_factories)
        {
            factories_by_type[cmd->return_handle_type].push_back(cmd);
        }

        // Collect all handle types that need to be generated (either have factories, methods, or intrinsics)
        std::set<std::string> all_handle_types;
        for (const auto &[type, _] : factories_by_type)
            all_handle_types.insert(type);
        for (const auto &[type, _] : methods_by_handle)
            all_handle_types.insert(type);
        // Also include handle types from this namespace (even if all commands are excluded - for intrinsics)
        if (handles_by_ns.count(ns))
        {
            for (const auto &type : handles_by_ns[ns])
            {
                all_handle_types.insert(type);
            }
        }

        emit_event_pods(out, defs, all_handle_types);
        for (const auto *e : page_events(defs, ns))
        {
            std::string pod = event_pod_name(defs, *e);
            if (pod.empty())
                continue;
            out << "// " << e->ns << " " << e->name << " event fields\n";
            out << "@pod\ntype " << pod << " {\n";
            for (size_t i = first_field(defs, *e); i < e->params.size(); i++)
                out << "    " << to_coi_type(e->params[i].type, e->params[i].handle_type, e->params[i].enum_type) << " "
                    << field_camel(e->params[i].name) << ";\n";
            out << "}\n\n";
        }

        // Generate each handle type with both static and instance methods combined
        for (const auto &handle_type : all_handle_types)
        {
            // Check for inheritance
            std::string extends = "";
            auto inherit_it = defs.handle_inheritance.find(handle_type);
            if (inherit_it != defs.handle_inheritance.end())
            {
                extends = inherit_it->second;
            }

            out << "// =========================================================\n";
            out << "// " << handle_type;
            if (!extends.empty())
            {
                out << " (extends " << extends << ")";
            }
            out << "\n";
            out << "// =========================================================\n\n";

            // Add @nocopy annotation for handle types (they are browser resources
            // that cannot be copied, only moved or referenced)
            // Skip if it extends another type - it will inherit @nocopy from parent
            if (extends.empty())
            {
                out << "@nocopy\n";
            }
            // webcc::Name in C++, whether or not any of its functions are whitelisted
            out << "@handle\n";
            {
                std::string handle_ns_key;
                auto ns_it2 = type_to_ns.find(handle_type);
                if (ns_it2 != type_to_ns.end())
                    handle_ns_key = ns_it2->second;
                for (const std::string &key : {handle_ns_key, handle_type})
                    if (!key.empty() && TYPE_ANNOTATIONS.count(key))
                        for (const auto &line : TYPE_ANNOTATIONS[key])
                            out << line << "\n";
            }
            out << "type " << handle_type;
            if (!extends.empty())
            {
                out << " extends " << extends;
            }
            out << " {\n";

            // Shared (static) factory methods first
            if (factories_by_type.count(handle_type))
            {
                out << "    // Shared methods (call as " << handle_type << ".methodName(...))\n";
                for (const auto *cmd : factories_by_type[handle_type])
                {
                    std::string coi_name = to_camel_case(cmd->func_name);
                    std::string return_type = to_coi_type(cmd->return_type, cmd->return_handle_type, cmd->return_enum_type);

                    out << "    @map(\"" << ns << "::" << cmd->func_name << "\")\n";
                    out << "    shared def " << coi_name << "(";
                    emit_param_list(out, defs, *cmd, 0);
                    out << "): " << return_type << "\n\n";
                }
            }

            // the namespace's own handle type also gets its handle-less functions
            if (handle_type == ns_type)
            {
                for (const auto *cmd : namespace_utils)
                {
                    std::string coi_name = to_camel_case(cmd->func_name);
                    std::string return_type = to_coi_type(cmd->return_type, cmd->return_handle_type, cmd->return_enum_type);
                    if (return_type.empty())
                        return_type = "void";
                    out << "    @map(\"" << ns << "::" << cmd->func_name << "\")\n";
                    out << "    shared def " << coi_name << "(";
                    emit_param_list(out, defs, *cmd, 0);
                    out << "): " << return_type << "\n\n";
                }
            }

            // Instance methods
            if (methods_by_handle.count(handle_type))
            {
                out << "    // Instance methods (call as instance.methodName(...))\n";
                for (const auto *cmd : methods_by_handle[handle_type])
                {
                    std::string coi_name = to_camel_case(cmd->func_name);
                    std::string return_type = to_coi_type(cmd->return_type, cmd->return_handle_type, cmd->return_enum_type);
                    if (return_type.empty())
                        return_type = "void";

                    out << "    @map(\"" << ns << "::" << cmd->func_name << "\")\n";
                    out << "    def " << coi_name << "(";

                    // Skip first param (it's the receiver/this)
                    emit_param_list(out, defs, *cmd, 1);
                    out << "): " << return_type << "\n\n";
                }
            }

            emit_event_methods(out, defs, handle_type);

            // Emit intrinsic definitions from whitelist for this handle type
            // Handle types like WebSocket, FetchRequest have intrinsics defined in the whitelist
            // We need to check which namespace this handle belongs to
            std::string handle_ns;
            auto ns_it = type_to_ns.find(handle_type);
            if (ns_it != type_to_ns.end())
            {
                handle_ns = ns_it->second;
            }
            // [namespace] applies to every handle type of the namespace, [Type] only to that type;
            // a shared def of [namespace] belongs to the namespace's own type (System.navigate), not
            // to another handle of it (Timeout)
            for (const std::string &key : {handle_ns, handle_type})
            {
                if (key.empty() || !INTRINSIC_DEFS.count(key))
                    continue;
                bool other_type = key == handle_ns && handle_type != capitalize(handle_ns);
                std::vector<std::string> comments;   // emitted with the def they come before
                for (const auto &def : INTRINSIC_DEFS[key])
                {
                    if (def[0] != '@')
                    {
                        comments.push_back(def);
                        continue;
                    }
                    if (other_type && def.find(" shared def ") != std::string::npos)
                    {
                        comments.clear();
                        continue;
                    }
                    for (const auto &c : comments)
                        out << "    " << c << "\n";
                    comments.clear();
                    out << "    " << def << "\n\n";
                }
            }

            out << "}\n\n";
        }


        // Generate namespace utilities as a type with shared methods (e.g., Storage.clear, System.log)
        // These are types with only shared (static) methods - not instantiable
        // skipped when the namespace type is a handle type, its block has them
        if ((!namespace_utils.empty() || !page_events(defs, ns).empty()) && !all_handle_types.count(ns_type))
        {
            // Check if we already generated this type (with factories or instance methods)
            if (!all_handle_types.count(ns_type))
            {
                out << "// =========================================================\n";
                out << "// " << ns_type << " (static utilities - not instantiable)\n";
                out << "// =========================================================\n";
                out << "// Usage: " << ns_type << ".methodName(...)\n\n";

                out << "type " << ns_type << " {\n";
                out << "    // Shared methods (call as " << ns_type << ".methodName(...))\n";
            }
            for (const auto *cmd : namespace_utils)
            {
                std::string coi_name = to_camel_case(cmd->func_name);
                std::string return_type = to_coi_type(cmd->return_type, cmd->return_handle_type, cmd->return_enum_type);
                if (return_type.empty())
                    return_type = "void";

                out << "    @map(\"" << ns << "::" << cmd->func_name << "\")\n";
                out << "    shared def " << coi_name << "(";
                emit_param_list(out, defs, *cmd, 0);
                out << "): " << return_type << "\n\n";
            }

            emit_page_event_methods(out, defs, ns);

            // Emit intrinsic definitions from whitelist for this namespace
            if (INTRINSIC_DEFS.count(ns))
            {
                for (const auto &def : INTRINSIC_DEFS[ns])
                {
                    out << "    " << def << "\n";
                    // Add blank line after @intrinsic/@inline definitions (not after comments)
                    if (def[0] == '@')
                    {
                        out << "\n";
                    }
                }
            }

            if (!all_handle_types.count(ns_type))
            {
                out << "}\n\n";
            }
        }


        out.close();
        std::cout << "[Coi] Generated " << filename << " with " << commands.size() << " functions" << std::endl;
    }

    // =========================================================
    // Generate main index file (defs/web/index.d.coi)
    // =========================================================
    {
        std::ofstream out("defs/web/index.d.coi");
        if (!out)
        {
            std::cerr << "[Coi] Error: Cannot create defs/web/index.d.coi" << std::endl;
            return 1;
        }

        out << "// GENERATED FILE - DO NOT EDIT\n";
        out << "// Coi Standard Library Index\n";
        out << "//\n";
        out << "// This file lists all available Coi definitions.\n";
        out << "// These map to the webcc library for web platform access.\n";
        out << "//\n";
        out << "// Available modules:\n";

        for (const auto &[ns, commands] : commands_by_ns)
        {
            out << "//   - " << ns << ".d.coi (" << commands.size() << " functions)\n";
        }

        out << "\n";
        out << "// =========================================================\n";
        out << "// All Handle Types\n";
        out << "// =========================================================\n\n";

        // List all handles with their inheritance
        for (const auto &handle : handles)
        {
            std::string extends = "";
            auto inherit_it = defs.handle_inheritance.find(handle);
            if (inherit_it != defs.handle_inheritance.end())
            {
                extends = inherit_it->second;
            }

            if (!extends.empty())
            {
                out << "// " << handle << " extends " << extends << "\n";
                out << "type " << handle << " extends " << extends << " {}\n\n";
            }
            else
            {
                out << "// " << handle << "\n";
                out << "@nocopy\n";
                out << "type " << handle << " {}\n\n";
            }
        }

        out << "// =========================================================\n";
        out << "// Language Constructs (built into Coi)\n";
        out << "// =========================================================\n";
        out << "//\n";
        out << "// The following functionality is handled by Coi language constructs:\n";
        out << "//\n";
        out << "// - init { ... }          : Runs once before the view\n";
        out << "// - mount { ... }         : Runs once after the view, DOM ready\n";
        out << "// - unmount { ... }       : Runs as the component is destroyed\n";
        out << "// - tick { ... }          : Main loop (replaces setMainLoop)\n";
        out << "// - style { ... }         : Scoped CSS styles for this component\n";
        out << "// - style global { ... }  : Global CSS styles (not scoped)\n";
        out << "// - onclick={handler}     : Click events (replaces addEventListener)\n";
        out << "// - view { ... }          : DOM generation\n";
        out << "// - component Name { }    : Component definition\n";
        out << "// - prop Type name        : Component properties\n";
        out << "// - mut Type name         : Mutable state\n";
        out << "//\n";

        out.close();
        std::cout << "[Coi] Generated defs/web/index.d.coi" << std::endl;
    }

    return 0;
}
