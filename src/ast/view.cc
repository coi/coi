#include <functional>
#include <algorithm>
#include <cctype>
#include <set>
#include "view.h"
#include "codegen_state.h"
#include "expressions.h"
#include "../defs/def_parser.h"
#include "../cli/error.h"
#include "formatter.h"
#include "../codegen/codegen_utils.h"

// Global set of components with scoped CSS (populated in main.cc before code generation)
std::set<std::string> g_components_with_scoped_css;

static int g_handle_block_counter = 0;

HandleBlock::HandleBlock() : name("_hb" + std::to_string(g_handle_block_counter++)) {}

std::string HandleBlock::next()
{
    int k = count++;
    return k == 0 ? name : name + " + " + std::to_string(k);
}

std::string HandleBlock::wrap(const std::string& code) const
{
    if (count == 0) return code;
    return "        int32_t " + name + " = webcc::reserve_deferred_handles(" + std::to_string(count) + ");\n" + code;
}

int ViewCodegenContext::row_bind(const std::string& el_var, const std::string& kind, const std::string& name, const std::string& value_code)
{
    if (!row) return -1;
    int slot = row->slots++;
    int b = (int)row->binds.size();
    row->binds.push_back({slot, kind, name, value_code, row_if, row_then});
    // the handle, and the value as the row shows it now: an update writes only what differs
    ss << "        _row.h[" << slot << "] = " << el_var << ";\n";
    ss << "        " << generate_formatter_block(std::vector<std::string>{value_code}, "_row.v[" + std::to_string(b) + "] = coi::string(") << "\n";
    return b;
}

void ViewCodegenContext::row_handler(const std::string& el_var, const std::string& code)
{
    // only a row that stands for an item (a keyed loop): its handlers have the item in them,
    // and a kept row's item may be another value now. A range row's index never changes
    if (!row || !row->rebind) return;
    int slot = row->slots++;
    ss << "        _row.h[" << slot << "] = " << el_var << ";\n";
    std::string again = code;
    std::string from = "(" + el_var + ",", to = "(_row.h[" + std::to_string(slot) + "],";
    for (size_t p = again.find(from); p != std::string::npos; p = again.find(from, p + to.size()))
        again.replace(p, from.size(), to);
    row->handlers.push_back({again, row_if, row_then});
}

// a kept row's own list of a component type
std::string row_comp_list(const std::string &qname)
{
    std::string field = qname;
    for (char &c : field)
        if (!isalnum((unsigned char)c)) c = '_';
    return "_row.k_" + field;
}

// Helper to map Coi types to C++ types for lambda params
static std::string coi_type_to_cpp(const std::string& type) {
    return convert_type(type);
}

// Helper to build lambda parameter list from callback param types
static std::string build_lambda_params_from_types(const std::vector<std::string>& param_types)
{
    std::string params;
    for (size_t i = 0; i < param_types.size(); i++)
    {
        if (i > 0)
            params += ", ";
        params += coi_type_to_cpp(param_types[i]) + " _arg" + std::to_string(i);
    }
    return params;
}

// a no-argument callback: a method by name is called; a call with its own arguments
// (&onRetry={load(page)}) runs as written, with what its arguments read (a loop's variable) copied in
static std::string no_arg_lambda(const ComponentProp &prop, const std::string &val)
{
    bool call = dynamic_cast<FunctionCall *>(prop.value.get()) || dynamic_cast<MethodCall *>(prop.value.get());
    return call ? "[=, this]() { " + val + "; }" : "[this]() { this->" + val + "(); }";
}

// Helper to build function call args list for forwarding
static std::string build_forward_args(size_t count)
{
    std::string args;
    for (size_t i = 0; i < count; i++)
    {
        if (i > 0)
            args += ", ";
        args += "_arg" + std::to_string(i);
    }
    return args;
}

// Helper to transform append_child calls to insert_before for anchor-based if regions
// Transforms: webcc::dom::append_child(_if_X_parent, _el[N]);
// To:         webcc::dom::insert_before(_if_X_parent, _el[N], _if_X_anchor);
// Also rewrites child component renders (which append their roots internally)
// to the anchor-aware form: X._view(_if_X_parent); -> X._view(_if_X_parent, _if_X_anchor);
// Nested regions that share this parent alias it (`_if_Y_parent = _if_X_parent;`)
// and append through the alias; those appends must land before the anchor too,
// otherwise a nested region that is already true when the outer one is
// created ends up after every later sibling.
static std::string rewrite_appends(const std::string& code, const std::string& parent, const std::string& if_anchor) {
    std::string result;
    std::string search_pattern = "webcc::dom::append_child(" + parent + ", ";
    size_t pos = 0;
    size_t last_pos = 0;

    while ((pos = code.find(search_pattern, last_pos)) != std::string::npos) {
        // Copy everything up to this point
        result += code.substr(last_pos, pos - last_pos);

        // Find the closing ");
        size_t end_pos = code.find(");", pos);
        if (end_pos == std::string::npos) {
            // Malformed, just copy the rest
            result += code.substr(pos);
            return result;
        }

        // Extract the element being appended
        size_t elem_start = pos + search_pattern.length();
        std::string elem = code.substr(elem_start, end_pos - elem_start);

        // Generate insert_before call
        result += "webcc::dom::insert_before(" + parent + ", " + elem + ", " + if_anchor + ");";

        last_pos = end_pos + 2; // Skip past ");"
    }

    // Copy remaining content
    result += code.substr(last_pos);

    // Child components attach their own roots inside view(); pass the anchor
    // through so they keep their position too (an invalid anchor appends).
    std::string view_pattern = "._view(" + parent + ");";
    std::string view_replacement = "._view(" + parent + ", " + if_anchor + ");";
    size_t vpos = 0;
    while ((vpos = result.find(view_pattern, vpos)) != std::string::npos) {
        result.replace(vpos, view_pattern.length(), view_replacement);
        vpos += view_replacement.length();
    }

    return result;
}

static std::string transform_to_insert_before(const std::string& code, const std::string& if_parent, const std::string& if_anchor) {
    std::string result = rewrite_appends(code, if_parent, if_anchor);

    // Collect every `_if_N_parent = <known parent>;` alias, transitively.
    std::set<std::string> parents{if_parent};
    bool grew = true;
    while (grew) {
        grew = false;
        size_t pos = 0;
        while ((pos = result.find("_parent = ", pos)) != std::string::npos) {
            size_t rhs_start = pos + 10;
            size_t rhs_end = result.find(";", rhs_start);
            if (rhs_end == std::string::npos) break;
            // walk back over the region id to the `_if_` prefix
            size_t id_start = pos;
            while (id_start > 0 && std::isdigit((unsigned char)result[id_start - 1])) id_start--;
            bool ok = id_start < pos && id_start >= 4 && result.compare(id_start - 4, 4, "_if_") == 0;
            std::string alias = ok ? result.substr(id_start - 4, pos + 7 - (id_start - 4)) : "";
            std::string rhs = result.substr(rhs_start, rhs_end - rhs_start);
            if (ok && parents.count(rhs) && !parents.count(alias)) {
                parents.insert(alias);
                grew = true;
            }
            pos = rhs_end;
        }
    }
    for (const auto& alias : parents) {
        if (alias == if_parent) continue;
        result = rewrite_appends(result, alias, if_anchor);
    }

    return result;
}

// Helper to build lambda parameter list from function call args
static std::string build_lambda_params(FunctionCall *func_call)
{
    std::string params;
    for (size_t i = 0; i < func_call->args.size(); i++)
    {
        if (i > 0)
            params += ", ";
        if (auto *id = dynamic_cast<Identifier *>(func_call->args[i].value.get()))
        {
            params += "int32_t " + cpp_name(id->name);
        }
        else
        {
            params += "int32_t _arg" + std::to_string(i);
        }
    }
    return params;
}

// Helper to build function call using lambda params instead of original args
// This ensures callbacks use the passed-in values rather than captured loop variables
static std::string build_lambda_call(FunctionCall *func_call)
{
    // Extract function name (before the arguments)
    std::string name = func_call->name;
    std::string result = name + "(";
    for (size_t i = 0; i < func_call->args.size(); i++)
    {
        if (i > 0)
            result += ", ";
        if (auto *id = dynamic_cast<Identifier *>(func_call->args[i].value.get()))
        {
            result += cpp_name(id->name);
        }
        else
        {
            result += "_arg" + std::to_string(i);
        }
    }
    result += ")";
    return result;
}

// Build minimal lambda capture: [this] outside loops, [this, var] inside loops.
// handler body for a webcc event attribute
// a handler written as a call gets the event after its own arguments, as oninput={typed(i)}
// gets the value: onpointerdown={grab(row)} calls grab(row, e) when grab takes the event too
static std::string view_event_call(const HTMLAttribute &attr, const ViewEventAttr &spec)
{
    auto *call = dynamic_cast<FunctionCall *>(attr.value.get());
    if (!call)
        return generate_event_call(*spec.method, "DOMElement", attr.value->raw_name(), "_e");
    std::string code = attr.value->to_webcc();
    auto *sig = ComponentTypeContext::instance().get_method_signature(call->name);
    if (!sig || sig->param_types.size() <= call->args.size())
        return code;
    std::string rest = event_call_args(*spec.method, "DOMElement", call->name, call->args.size(), "_e");
    return call_with_last_arg(code, rest);
}

static std::string build_lambda_capture(const std::string &loop_var_name)
{
    if (loop_var_name.empty())  // Not in a loop - just capture this
    {
        return "[this]";
    }
    // In loop: capture loop var by value so lambda survives loop iteration (nested loops: "r, t")
    std::string names;
    size_t start = 0;
    while (start <= loop_var_name.size())
    {
        size_t comma = loop_var_name.find(", ", start);
        std::string one = loop_var_name.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        names += (names.empty() ? "" : ", ") + cpp_name(one);
        if (comma == std::string::npos) break;
        start = comma + 2;
    }
    return "[this, " + names + "]";
}

// Collect member reference names from view children (recursive)
static void collect_member_refs(ASTNode* node, std::vector<std::string>& refs) {
    if (auto comp = dynamic_cast<ComponentInstantiation*>(node)) {
        if (comp->is_member_reference) {
            refs.push_back(comp->member_name);
        }
    }
    if (auto el = dynamic_cast<HTMLElement*>(node)) {
        for (auto& child : el->children) {
            collect_member_refs(child.get(), refs);
        }
    }
    if (auto viewIf = dynamic_cast<ViewIfStatement*>(node)) {
        for (auto& child : viewIf->then_children) {
            collect_member_refs(child.get(), refs);
        }
        for (auto& child : viewIf->else_children) {
            collect_member_refs(child.get(), refs);
        }
    }
}

// View text is written as HTML, so decode the common entities (&nbsp; &amp;
// &lt; &gt; &quot; &#39; &#NNN; &#xHH;) and escape the result as a C++ literal.
static void append_utf8(std::string &out, unsigned cp)
{
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
}

static std::string decode_entities(const std::string &s)
{
    static const std::pair<const char *, unsigned> named[] = {
        {"nbsp", 0xA0}, {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
        {"middot", 0xB7}, {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"rarr", 0x2192}, {"larr", 0x2190},
        {"copy", 0xA9}, {"times", 0xD7}, {"bull", 0x2022}, {"deg", 0xB0}};
    std::string out;
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] != '&') { out += s[i]; continue; }
        size_t semi = s.find(';', i);
        if (semi == std::string::npos || semi - i > 10) { out += s[i]; continue; }
        std::string name = s.substr(i + 1, semi - i - 1);
        unsigned cp = 0;
        bool ok = false;
        if (!name.empty() && name[0] == '#')
        {
            try { cp = (name.size() > 1 && (name[1] == 'x' || name[1] == 'X')) ? std::stoul(name.substr(2), nullptr, 16) : std::stoul(name.substr(1)); ok = true; }
            catch (...) { ok = false; }
        }
        else
        {
            for (const auto &e : named) if (name == e.first) { cp = e.second; ok = true; break; }
        }
        if (!ok) { out += s[i]; continue; }
        append_utf8(out, cp);
        i = semi;
    }
    return out;
}

std::string TextNode::to_webcc() { return cpp_string_literal(decode_entities(text)); }

// ---- static skeletons -------------------------------------------------------------------------
// An element whose tag, static attributes and static text are known when compiling, together with
// the static elements and text under it, is built once (by the first instance, with the usual
// commands) into a subtree kept off the page and saved as a template; every instance after that
// takes a clone of it with one command instead of one per node. Only what differs per instance is
// set on the clone: attribute and text expressions, listeners, refs, and the dynamic children
// (components, if and for regions, expressions), each inserted before the static sibling that
// follows it. A lone element stays as it was; a template pays off from two nodes up.
struct Skeleton {
    int id;
    int count = 0;        // nodes in document order, the root is 0
    std::string build;    // the one-time construction, on the handles _td<id> + k
    std::string node(int k) const { return "webcc::DOMElement(_td" + std::to_string(id) + " + " + std::to_string(k) + ")"; }
    std::string clone_node(int k) const { return "_tb" + std::to_string(id) + " + " + std::to_string(k); }
};
static int g_template_counter = 0;

// a string literal with nothing to interpolate: the attribute values and text a skeleton can carry
static const StringLiteral *plain_string(ASTNode *node)
{
    auto *lit = dynamic_cast<StringLiteral *>(node);
    return lit && lit->is_static() ? lit : nullptr;
}
static std::string plain_text(const StringLiteral &lit)
{
    std::string text;
    for (auto &p : lit.parts) text += p.content;
    return text;
}

static bool is_listener_attr(const std::string &name)
{
    return DefSchema::instance().find_view_event_attr(name) || DefSchema::instance().view_option_attrs().count(name) ||
           name == "onclick" || name == "oninput" || name == "onchange" || name == "onkeydown";
}

// an attribute the skeleton can carry: a plain literal, not a listener, not a select's value (a property)
static bool skeleton_attr(const HTMLElement &el, const HTMLAttribute &attr)
{
    if (is_listener_attr(attr.name)) return false;
    if (bool_attr_property(attr.name)) return false;   // set as a property, "false" for off
    if (el.tag == "select" && attr.name == "value") return false;
    return plain_string(attr.value.get()) != nullptr;
}

static bool has_element_children(const HTMLElement &el)
{
    for (auto &child : el.children)
        if (dynamic_cast<HTMLElement *>(child.get()) || dynamic_cast<ComponentInstantiation *>(child.get()) ||
            dynamic_cast<ViewIfStatement *>(child.get()) || dynamic_cast<ViewForRangeStatement *>(child.get()) ||
            dynamic_cast<ViewForEachStatement *>(child.get()) || dynamic_cast<ViewRawElement *>(child.get()) ||
            dynamic_cast<RoutePlaceholder *>(child.get()))
            return true;
    return false;
}

// a static text node beside elements: literal text, or a plain string in braces
static bool skeleton_text_node(ASTNode *node) { return dynamic_cast<TextNode *>(node) || plain_string(node); }

// the element's whole text when every child is literal: one text node in the skeleton. Text with a
// newline stays on the per-instance path, where innerText turns it into <br>s
static bool skeleton_text_content(const HTMLElement &el, std::string &text)
{
    if (el.children.empty() || has_element_children(el)) return false;
    text.clear();
    for (auto &child : el.children)
    {
        if (auto *t = dynamic_cast<TextNode *>(child.get())) text += decode_entities(t->text);
        else if (auto *lit = plain_string(child.get())) text += plain_text(*lit);
        else return false;
    }
    return text.find('\n') == std::string::npos;
}

// the nodes a skeleton rooted at el would have, remembered on every element under it
static int plan_skeleton(HTMLElement &el)
{
    int n = 1;
    std::string text;
    if (skeleton_text_content(el, text))
        n += text.empty() ? 0 : 1;
    else if (has_element_children(el))
        for (auto &child : el.children)
        {
            if (auto *e = dynamic_cast<HTMLElement *>(child.get())) n += plan_skeleton(*e);
            else if (skeleton_text_node(child.get())) n += 1;
        }
    el.tpl_size = n;
    return n;
}

std::string ComponentInstantiation::to_webcc() { return ""; }

void ComponentInstantiation::generate_code(ViewCodegenContext& ctx)
{
    std::string instance_name;

    // Handle member reference (e.g., <a/> where "a" is a member variable of component type)
    if (is_member_reference)
    {
        instance_name = cpp_name(member_name);
        
        // Set props on the existing member
        for (auto &prop : props)
        {
            std::string val = prop.value->to_webcc();
            if (prop.is_callback && !prop.callback_param_types.empty())
            {
                // Callback with params: generate lambda that forwards args
                std::string lambda_params = build_lambda_params_from_types(prop.callback_param_types);
                std::string forward_args = build_forward_args(prop.callback_param_types.size());
                ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = coi::bound(this, [this](" << lambda_params << ") { return this->" << val << "(" << forward_args << "); });\n";
            }
            else if (ctx.method_names.count(prop.value->raw_name()) || prop.is_callback)
            {
                // No-param callback or method reference
                ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = coi::bound(this, " << no_arg_lambda(prop, val) << ");\n";
            }
            else if (prop.is_reference)
            {
                // Actual reference: pointer to variable
                ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = &(" << val << ");\n";
            }
            else
            {
                ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = " << val << ";\n";
            }
        }

        // Call view on the existing member (component persists, only view is re-rendered)
        if (!ctx.parent.empty())
        {
            ctx.ss << "        " << instance_name << "._view(" << ctx.parent << ");\n";
        }
        else
        {
            ctx.ss << "        " << instance_name << "._view();\n";
        }
        return;
    }

    std::string qname = qualified_name(module_prefix, component_name);
    int id = ctx.component_counters[qname]++;

    if (ctx.in_loop)
    {
        // a kept row owns its components: they go with it, nothing piles up in a list of the
        // component's
        std::string vector_name = ctx.row ? row_comp_list(qname) : "_loop_" + qname + "s";
        if (ctx.row)
            ctx.row->comp_types.insert(qname);
        instance_name = (ctx.row ? vector_name : cpp_name(vector_name)) + "[" + (ctx.row ? vector_name : cpp_name(vector_name)) + ".size() - 1]";
        // made in its place: a component whose members point at its own fields (a child given
        // &field) must not be built as a temporary and moved, or they point at the temporary
        ctx.ss << "        " << vector_name << ".emplace_back();\n";
        // one alias per instance: two components in the same loop body share a scope
        std::string alias = "_inst_" + qname + "_" + std::to_string(id);
        ctx.ss << "        auto& " << alias << " = " << instance_name << ";\n";
        instance_name = alias;
        if (ctx.row)
        {
            // a kept row keeps the instance and sets again only the props that came out different
            int index = (int)ctx.row->comps.size();
            std::string update;
            for (auto &prop : props)
            {
                std::string val = prop.value->to_webcc();
                std::string field = "_inst." + cpp_name(prop.name);
                if (prop.is_callback && !prop.callback_param_types.empty())
                    update += "            " + field + " = [this](" + build_lambda_params_from_types(prop.callback_param_types) + ") { return this->" + val + "(" + build_forward_args(prop.callback_param_types.size()) + "); };\n";
                else if (ctx.method_names.count(prop.value->raw_name()) || prop.is_callback)
                    update += "            " + field + " = " + no_arg_lambda(prop, val) + ";\n";
                else if (prop.is_reference)
                    update += "            if (coi_set_prop(" + field + ", &(" + val + "))) _inst._update_" + prop.name + "();\n";
                else
                    update += "            if (coi_set_prop(" + field + ", " + val + ")) _inst._update_" + prop.name + "();\n";
            }
            ctx.row->comps.push_back({index, qname, update, ctx.row_if, ctx.row_then});
            ctx.ss << "        _row.c" << index << " = &" << alias << ";\n";
        }
    }
    else
    {
        instance_name = qname + "_" + std::to_string(id);
    }

    // Set props
    for (auto &prop : props)
    {
        std::string val = prop.value->to_webcc();
        if (prop.is_callback && !prop.callback_param_types.empty())
        {
            // Callback with params: generate lambda that forwards args
            std::string lambda_params = build_lambda_params_from_types(prop.callback_param_types);
            std::string forward_args = build_forward_args(prop.callback_param_types.size());
            ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = [this](" << lambda_params << ") { return this->" << val << "(" << forward_args << "); };\n";
        }
        else if (ctx.method_names.count(prop.value->raw_name()) || prop.is_callback)
        {
            // No-param callback or method reference
            ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = " << no_arg_lambda(prop, val) << ";\n";
        }
        else if (prop.is_reference)
        {
            // Actual reference: pointer to variable
            ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = &(" << val << ");\n";
        }
        else
        {
            ctx.ss << "        " << instance_name << "." << cpp_name(prop.name) << " = " << val << ";\n";
        }
    }

    // For reference props, set up onChange callback
    if (!ctx.in_loop)
    {
        for (auto &prop : props)
        {
            if (prop.is_reference && prop.is_mutable_def)
            {
                std::string callback_name = "on" + std::string(1, std::toupper(prop.name[0])) + prop.name.substr(1) + "Change";

                std::set<std::string> prop_deps;
                prop.value->collect_dependencies(prop_deps);

                // what shows the value may come later in the view than the child: the
                // component works that out at the end (_ref_written_<dep>)
                std::string update_calls;
                for (const auto &dep : prop_deps)
                {
                    if (dep.empty() || !std::all_of(dep.begin(), dep.end(), [](char c) { return std::isalnum((unsigned char)c) || c == '_'; }))
                        continue;
                    g_inline_ref_writes.insert(dep);
                    update_calls += "_ref_written_" + dep + "(); ";
                }

                if (!update_calls.empty())
                {
                    ctx.ss << "        " << instance_name << "." << callback_name << " = [this]() { " << update_calls << "};\n";
                }
            }
        }
    }

    // Call view
    if (!ctx.parent.empty())
    {
        ctx.ss << "        " << instance_name << "._view(" << ctx.parent << ");\n";
    }
    else
    {
        ctx.ss << "        " << instance_name << "._view();\n";
    }
}

void ComponentInstantiation::collect_dependencies(std::set<std::string> &deps)
{
    for (auto &prop : props)
    {
        prop.value->collect_dependencies(deps);
    }
}

std::string HTMLElement::to_webcc() { return ""; }

// Helper to generate code for a view child node
static void generate_view_child(ASTNode *child, ViewCodegenContext& ctx)
{
    if (auto el = dynamic_cast<HTMLElement *>(child))
    {
        el->generate_code(ctx);
    }
    else if (auto comp = dynamic_cast<ComponentInstantiation *>(child))
    {
        comp->generate_code(ctx);
    }
    else if (auto viewIf = dynamic_cast<ViewIfStatement *>(child))
    {
        viewIf->generate_code(ctx);
    }
    else if (auto viewFor = dynamic_cast<ViewForRangeStatement *>(child))
    {
        viewFor->generate_code(ctx);
    }
    else if (auto viewForEach = dynamic_cast<ViewForEachStatement *>(child))
    {
        viewForEach->generate_code(ctx);
    }
    else if (auto rawEl = dynamic_cast<ViewRawElement *>(child))
    {
        rawEl->generate_code(ctx);
    }
    else if (auto routePlaceholder = dynamic_cast<RoutePlaceholder *>(child))
    {
        // Route placeholder - create anchor comment for inserting routed components
        ctx.ss << "        _route_parent = " << ctx.parent << ";\n";
        ctx.ss << "        _route_anchor = webcc::DOMElement(" << ctx.next_handle() << ");\n";
        ctx.ss << "        webcc::dom::create_comment_deferred(_route_anchor, \"coi-route\");\n";
        ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", _route_anchor);\n";
    }
    else if (auto textNode = dynamic_cast<TextNode *>(child))
    {
        // Handle text nodes mixed with elements - create a text node
        int text_id = ctx.counter++;
        std::string text_var = ctx.in_loop ? "_el_" + std::to_string(text_id) : "_el[" + std::to_string(text_id) + "]";
        if (ctx.in_loop) {
            ctx.ss << "        webcc::handle " << text_var << " = webcc::handle(" << ctx.next_handle() << ");\n";
        } else {
            ctx.ss << "        " << text_var << " = webcc::DOMElement(" << ctx.next_handle() << ");\n";
        }
        ctx.ss << "        webcc::dom::create_text_node_deferred(" << text_var << ", " << textNode->to_webcc() << ");\n";
        ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", " << text_var << ");\n";
    }
    else if (auto expr = dynamic_cast<Expression *>(child))
    {
        // Handle expression children (interpolations like {feature.text}) mixed with elements
        int text_id = ctx.counter++;
        std::string text_var = ctx.in_loop ? "_el_" + std::to_string(text_id) : "_el[" + std::to_string(text_id) + "]";
        if (ctx.in_loop) {
            ctx.ss << "        webcc::handle " << text_var << " = webcc::handle(" << ctx.next_handle() << ");\n";
        } else {
            ctx.ss << "        " << text_var << " = webcc::DOMElement(" << ctx.next_handle() << ");\n";
        }
        
        std::string code = expr->to_webcc();
        bool is_static = expr->is_static();
        
        if (is_static) {
            ctx.ss << "        webcc::dom::create_text_node_deferred(" << text_var << ", " << code << ");\n";
        } else {
            // Use formatter for dynamic content
            std::vector<std::string> parts = {code};
            ctx.ss << "        " << generate_formatter_block(parts, "webcc::dom::create_text_node_deferred(" + text_var + ", ") << "\n";
            
            ctx.row_bind(text_var, "textnode", "", code);
            // Add binding for reactivity (only outside loops)
            if (!ctx.in_loop) {
                Binding b;
                b.element_id = text_id;
                b.type = "textnode";  // Special type for standalone text nodes
                b.value_code = code;
                b.expr = expr;
                expr->collect_dependencies(b.dependencies);
                expr->collect_member_dependencies(b.member_dependencies);
                ctx.bindings.push_back(b);
            }
        }
        ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", " << text_var << ");\n";
    }
}

void HTMLElement::generate_code(ViewCodegenContext& ctx)
{
    // a skeleton of two nodes or more: built once, cloned per instance (see Skeleton)
    if (!ctx.tpl && plan_skeleton(*this) >= 2)
    {
        Skeleton sk{g_template_counter++, tpl_size};
        std::stringstream inst;
        ViewCodegenContext tctx{inst, ctx.parent, ctx.counter, ctx.event_handlers, ctx.bindings,
            ctx.component_counters, ctx.method_names, ctx.parent_component_name, ctx.in_loop,
            ctx.loop_regions, ctx.loop_counter, ctx.if_regions, ctx.if_counter, ctx.loop_var_name, ctx.handles,
            &sk, -1, 0};
        tctx.row = ctx.row;
        tctx.row_if = ctx.row_if;
        tctx.row_then = ctx.row_then;
        generate_code(tctx);
        std::string id = std::to_string(sk.id), n = std::to_string(sk.count);
        ctx.ss << "        static bool _tpl" << id << " = false;\n";
        ctx.ss << "        if (!_tpl" << id << ") {\n";
        ctx.ss << "            _tpl" << id << " = true;\n";
        ctx.ss << "            int32_t _td" << id << " = webcc::reserve_deferred_handles(" << n << ");\n";
        ctx.ss << sk.build;
        ctx.ss << "            webcc::dom::save_template(" << id << ", webcc::handle(_td" << id << "), " << n << ");\n";
        ctx.ss << "        }\n";
        ctx.ss << "        int32_t _tb" << id << " = webcc::reserve_deferred_handles(" << n << ");\n";
        ctx.ss << "        webcc::dom::clone_template(webcc::handle(_tb" << id << "), " << id << ", " << n << ");\n";
        ctx.ss << inst.str();
        return;
    }
    Skeleton *tpl = ctx.tpl;
    int k = ctx.tpl_k;

    int my_id = ctx.counter++;
    std::string var;
    std::string select_value;

    bool has_scoped_css = g_components_with_scoped_css.count(ctx.parent_component_name) > 0;

    // the element: a node of the clone, or made here
    std::string handle_expr = tpl ? tpl->clone_node(k) : ctx.next_handle();
    if (ctx.in_loop)
    {
        var = "_el_" + std::to_string(my_id);
        ctx.ss << "        webcc::handle " << var << " = webcc::handle(" << handle_expr << ");\n";
    }
    else
    {
        var = "_el[" + std::to_string(my_id) + "]";
        ctx.ss << "        " << var << " = webcc::DOMElement(" << handle_expr << ");\n";
    }
    if (tpl)
    {
        std::string node = tpl->node(k);
        if (has_scoped_css)
            tpl->build += "            webcc::dom::create_element_deferred_scoped(" + node + ", \"" + tag + "\", \"" + ctx.parent_component_name + "\");\n";
        else
            tpl->build += "            webcc::dom::create_element_deferred(" + node + ", \"" + tag + "\");\n";
        for (auto &attr : attributes)
            if (skeleton_attr(*this, attr))
                tpl->build += "            webcc::dom::set_attribute(" + node + ", \"" + attr.name + "\", " + attr.value->to_webcc() + ");\n";
        if (ctx.tpl_parent >= 0)
            tpl->build += "            webcc::dom::append_child(" + tpl->node(ctx.tpl_parent) + ", " + node + ");\n";
    }
    else if (has_scoped_css)
        ctx.ss << "        webcc::dom::create_element_deferred_scoped(" << var << ", \"" << tag << "\", \"" << ctx.parent_component_name << "\");\n";
    else
        ctx.ss << "        webcc::dom::create_element_deferred(" << var << ", \"" << tag << "\");\n";

    if (!ref_binding.empty())
    {
        ctx.ss << "        " << cpp_name(ref_binding) << " = " << var << ";\n";
    }

    // webcc event attributes, one handler per event, switch on the first field
    {
        const auto &options = DefSchema::instance().view_option_attrs();
        std::map<std::string, std::string> option_values; // Coi type -> expression
        for (auto &attr : attributes)
            if (auto it = options.find(attr.name); it != options.end())
                option_values[it->second] = attr.value->to_webcc();

        struct PerEvent
        {
            const ViewEventAttr *spec = nullptr;
            std::string whole;  // on<event>= handler
            std::string cases;  // switch cases of per-value handlers
        };
        std::map<std::string, PerEvent> events; // by type, in a stable order
        for (auto &attr : attributes)
        {
            const ViewEventAttr *spec = DefSchema::instance().find_view_event_attr(attr.name);
            if (!spec)
                continue;
            PerEvent &pe = events[spec->type];
            pe.spec = spec;
            std::string call = view_event_call(attr, *spec);
            // a handler of a cancellable event that returns true: the browser does nothing more with it
            if (SchemaEventSpec::parse(spec->method->mapping_value).cancel)
            {
                auto *fc = dynamic_cast<FunctionCall *>(attr.value.get());
                auto *sig = ComponentTypeContext::instance().get_method_signature(fc ? fc->name : attr.value->raw_name());
                if (sig && sig->return_type == "bool")
                    call = "if (" + call + ") webcc::dom::prevent_default()";
            }
            if (spec->phase.empty())
                pe.whole = call + ";";
            else
                pe.cases += "case " + spec->phase_enum + "::" + spec->phase + ": " + call + "; break; ";
        }

        std::set<std::string> listened;
        for (auto &[type, pe] : events)
        {
            SchemaEventSpec es = SchemaEventSpec::parse(pe.spec->method->mapping_value);
            std::string body = pe.whole;
            if (!pe.cases.empty())
            {
                // switch (static_cast<PointerPhase>(_e.phase)) { case PointerPhase::Down: ... }
                body += "switch ((int)_e." + es.fields[0] + ") { " + pe.cases + "default: break; }";
            }
            if (listened.insert(es.listen).second)
            {
                std::string args;
                for (const auto &lp : es.listen_params)
                {
                    auto own = option_values.find(lp.type);
                    std::string value = own != option_values.end() ? own->second : lp.value;
                    std::string cpp = DefSchema::instance().webcc_cast_type(lp.type);
                    args += ", " + (cpp.empty() ? value : "static_cast<" + cpp + ">(" + value + ")");
                }
                ctx.ss << "        webcc::" << es.ns << "::" << es.listen << "(" << var << args << ");\n";
            }
            std::string full = "webcc::" + es.struct_name();
            if (ctx.in_loop)
            {
                std::string capture = build_lambda_capture(ctx.loop_var_name); std::streampos _hm = ctx.ss.tellp();
                ctx.ss << "        coi_events<" << full << ">.set(" << var << ", " << capture << "(const " << full
                       << "& _e) { (void)_e; " << body << " }, this);\n";
                ctx.row_handler(var, ctx.ss.str().substr((size_t)_hm));
            }
            else
                ctx.event_handlers.push_back({my_id, type, body, true});
        }
    }

    // Attributes
    for (auto &attr : attributes)
    {
        if (DefSchema::instance().find_view_event_attr(attr.name) || DefSchema::instance().view_option_attrs().count(attr.name))
            continue;
        if (attr.name == "onclick")
        {
            ctx.ss << "        webcc::dom::add_click_listener(" << var << ");\n";
            bool is_call = dynamic_cast<FunctionCall *>(attr.value.get()) != nullptr;
            if (ctx.in_loop)
            {
                // In loops, register handler inline with lambda capturing loop variable
                std::string capture = build_lambda_capture(ctx.loop_var_name); std::streampos _hm = ctx.ss.tellp();
                std::string handler_code = attr.value->to_webcc();
                if (is_call)
                    ctx.ss << "        g_dispatcher.set(" << var << ", " << capture << "() { " << handler_code << "; }, this);\n";
                else
                    ctx.ss << "        g_dispatcher.set(" << var << ", " << capture << "() { " << handler_code << "(); }, this);\n";
                ctx.row_handler(var, ctx.ss.str().substr((size_t)_hm));
            }
            else
            {
                ctx.event_handlers.push_back({my_id, "click", attr.value->to_webcc(), is_call});
            }
        }
        else if (attr.name == "oninput")
        {
            ctx.ss << "        webcc::dom::add_input_listener(" << var << ");\n";
            bool is_call = dynamic_cast<FunctionCall *>(attr.value.get()) != nullptr;
            if (ctx.in_loop)
            {
                std::string capture = build_lambda_capture(ctx.loop_var_name); std::streampos _hm = ctx.ss.tellp();
                std::string handler_code = attr.value->to_webcc();
                if (is_call)
                    ctx.ss << "        g_input_dispatcher.set(" << var << ", " << capture << "(const coi::string& _value) { " << call_with_last_arg(handler_code, "_value") << "; }, this);\n";
                else
                    ctx.ss << "        g_input_dispatcher.set(" << var << ", " << capture << "(const coi::string& _value) { " << handler_code << "(_value); }, this);\n";
                ctx.row_handler(var, ctx.ss.str().substr((size_t)_hm));
            }
            else
            {
                ctx.event_handlers.push_back({my_id, "input", attr.value->to_webcc(), is_call});
            }
        }
        else if (attr.name == "onchange")
        {
            ctx.ss << "        webcc::dom::add_change_listener(" << var << ");\n";
            bool is_call = dynamic_cast<FunctionCall *>(attr.value.get()) != nullptr;
            if (ctx.in_loop)
            {
                std::string capture = build_lambda_capture(ctx.loop_var_name); std::streampos _hm = ctx.ss.tellp();
                std::string handler_code = attr.value->to_webcc();
                if (is_call)
                    ctx.ss << "        g_change_dispatcher.set(" << var << ", " << capture << "(const coi::string& _value) { " << call_with_last_arg(handler_code, "_value") << "; }, this);\n";
                else
                    ctx.ss << "        g_change_dispatcher.set(" << var << ", " << capture << "(const coi::string& _value) { " << handler_code << "(_value); }, this);\n";
                ctx.row_handler(var, ctx.ss.str().substr((size_t)_hm));
            }
            else
            {
                ctx.event_handlers.push_back({my_id, "change", attr.value->to_webcc(), is_call});
            }
        }
        else if (attr.name == "onkeydown")
        {
            ctx.ss << "        webcc::dom::add_keydown_listener(" << var << ");\n";
            bool is_call = dynamic_cast<FunctionCall *>(attr.value.get()) != nullptr;
            if (ctx.in_loop)
            {
                std::string capture = build_lambda_capture(ctx.loop_var_name); std::streampos _hm = ctx.ss.tellp();
                std::string handler_code = attr.value->to_webcc();
                if (is_call)
                    ctx.ss << "        g_keydown_dispatcher.set(" << var << ", " << capture << "(int _keycode) { " << call_with_last_arg(handler_code, "_keycode") << "; }, this);\n";
                else
                    ctx.ss << "        g_keydown_dispatcher.set(" << var << ", " << capture << "(int _keycode) { " << handler_code << "(_keycode); }, this);\n";
                ctx.row_handler(var, ctx.ss.str().substr((size_t)_hm));
            }
            else
            {
                ctx.event_handlers.push_back({my_id, "keydown", attr.value->to_webcc(), is_call});
            }
        }
        else
        {
            if (tpl && skeleton_attr(*this, attr))
                continue;
            std::string val = attr.value->to_webcc();
            // a select's value only takes once its options exist, and only as a property
            if (tag == "select" && attr.name == "value")
                select_value = val;
            else if (const char *prop = bool_attr_property(attr.name))
                ctx.ss << "        webcc::dom::set_property(" << var << ", \"" << prop << "\", coi_bool_attr(" << val << "));\n";
            else
                ctx.ss << "        webcc::dom::set_attribute(" << var << ", \"" << attr.name << "\", " << val << ");\n";
            if (!attr.value->is_static())
            {
                if (tag == "select" && attr.name == "value")
                    ctx.row_bind(var, "value", "value", val);
                else if (const char *prop = bool_attr_property(attr.name))
                    ctx.row_bind(var, "prop", prop, val);
                else
                    ctx.row_bind(var, attr.name == "value" ? "value" : "attr", attr.name, val);
            }

            if (!attr.value->is_static() && !ctx.in_loop)
            {
                Binding b;
                b.element_id = my_id;
                b.type = "attr";
                b.name = attr.name;
                b.value_code = val;
                b.expr = attr.value.get();
                attr.value->collect_dependencies(b.dependencies);
                attr.value->collect_member_dependencies(b.member_dependencies);
                ctx.bindings.push_back(b);
            }
        }
    }

    // Append to parent; a node inside a skeleton is in the clone already
    if (!ctx.parent.empty() && !(tpl && ctx.tpl_parent >= 0))
    {
        ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", " << var << ");\n";
    }
    // autofocus: the browser honors the attribute once per document, so an input that shows up
    // later (an <if>, a new row) is focused here, once it is in the page. "false" means no
    for (auto &attr : attributes)
    {
        if (attr.name != "autofocus")
            continue;
        if (auto *str = dynamic_cast<StringLiteral *>(attr.value.get()); str && !str->value.empty() && str->value != "true" && str->value != "autofocus")
            continue;
        if (dynamic_cast<StringLiteral *>(attr.value.get()))
            ctx.ss << "        webcc::dom::focus(" << var << ");\n";
        else
            ctx.ss << "        if (coi::string(" << attr.value->to_webcc() << ") != \"false\") webcc::dom::focus(" << var << ");\n";
    }

    // Children
    bool has_elements = false;
    for (auto &child : children)
    {
        if (dynamic_cast<HTMLElement *>(child.get()) || dynamic_cast<ComponentInstantiation *>(child.get()) ||
            dynamic_cast<ViewIfStatement *>(child.get()) || dynamic_cast<ViewForRangeStatement *>(child.get()) ||
            dynamic_cast<ViewForEachStatement *>(child.get()) || dynamic_cast<ViewRawElement *>(child.get()) ||
            dynamic_cast<RoutePlaceholder *>(child.get()))
            has_elements = true;
    }

    if (has_elements)
    {
        // Check if there's exactly one child and it's a for-each loop
        if (children.size() == 1) {
            if (auto forEach = dynamic_cast<ViewForEachStatement *>(children[0].get())) {
                forEach->is_only_child = true;
            }
        }
        int next_k = k + 1;   // in a skeleton: the node index the next static child takes
        for (size_t ci = 0; ci < children.size(); ci++)
        {
            ASTNode *child = children[ci].get();
            if (!tpl)
            {
                auto child_ctx = ctx.with_parent(var);
                generate_view_child(child, child_ctx);
                continue;
            }
            if (auto *e = dynamic_cast<HTMLElement *>(child))
            {
                auto child_ctx = ctx.with_parent(var);
                child_ctx.tpl = tpl;
                child_ctx.tpl_parent = k;
                child_ctx.tpl_k = next_k;
                e->generate_code(child_ctx);
                next_k += e->tpl_size;
                continue;
            }
            if (skeleton_text_node(child))
            {
                // a static text node, with a handle of its own as before (a sibling may be put before it)
                int text_id = ctx.counter++;
                std::string text_var = ctx.in_loop ? "_el_" + std::to_string(text_id) : "_el[" + std::to_string(text_id) + "]";
                if (ctx.in_loop)
                    ctx.ss << "        webcc::handle " << text_var << " = webcc::handle(" << tpl->clone_node(next_k) << ");\n";
                else
                    ctx.ss << "        " << text_var << " = webcc::DOMElement(" << tpl->clone_node(next_k) << ");\n";
                tpl->build += "            webcc::dom::create_text_node_deferred(" + tpl->node(next_k) + ", " + child->to_webcc() + ");\n";
                tpl->build += "            webcc::dom::append_child(" + tpl->node(k) + ", " + tpl->node(next_k) + ");\n";
                next_k++;
                continue;
            }
            // dynamic: made as always, and put before the static sibling that follows it, if any
            bool follows = false;
            for (size_t j = ci + 1; j < children.size() && !follows; j++)
                follows = dynamic_cast<HTMLElement *>(children[j].get()) || skeleton_text_node(children[j].get());
            std::stringstream dyn;
            ViewCodegenContext dctx{dyn, var, ctx.counter, ctx.event_handlers, ctx.bindings,
                ctx.component_counters, ctx.method_names, ctx.parent_component_name, ctx.in_loop,
                ctx.loop_regions, ctx.loop_counter, ctx.if_regions, ctx.if_counter, ctx.loop_var_name, ctx.handles};
            dctx.row = ctx.row;
            dctx.row_if = ctx.row_if;
            dctx.row_then = ctx.row_then;
            generate_view_child(child, dctx);
            ctx.ss << (follows ? transform_to_insert_before(dyn.str(), var, "webcc::handle(" + tpl->clone_node(next_k) + ")") : dyn.str());
        }
        if (!select_value.empty())
            ctx.ss << "        webcc::dom::set_property(" << var << ", \"value\", " << select_value << ");\n";
    }
    else if (std::string text; tpl && skeleton_text_content(*this, text))
    {
        // one static text node in the skeleton
        if (!text.empty())
        {
            tpl->build += "            webcc::dom::create_text_node_deferred(" + tpl->node(k + 1) + ", " + cpp_string_literal(text) + ");\n";
            tpl->build += "            webcc::dom::append_child(" + tpl->node(k) + ", " + tpl->node(k + 1) + ");\n";
        }
    }
    else
    {
        // Text content
        std::string code;
        bool all_static = true;
        bool generated_inline = false;

        for (auto &child : children)
        {
            std::string c = child->to_webcc();
            if (!(c.size() >= 2 && c.front() == '"' && c.back() == '"'))
            {
                all_static = false;
                break;
            }
        }

        if (children.size() == 1 && all_static)
        {
            code = children[0]->to_webcc();
        }
        else if (children.size() == 1 && !all_static)
        {
            generated_inline = true;
            std::vector<std::string> parts = {children[0]->to_webcc()};
            ctx.ss << "        " << generate_formatter_block(parts, "webcc::dom::set_inner_text(" + var + ", ") << "\n";
        }
        else if (children.size() > 1)
        {
            if (all_static)
            {
                std::string args;
                bool first = true;
                for (auto &child : children)
                {
                    if (!first)
                        args += ", ";
                    args += child->to_webcc();
                    first = false;
                }
                code = "coi::string::concat(" + args + ")";
            }
            else
            {
                generated_inline = true;
                std::vector<std::string> parts;
                for (auto &child : children)
                {
                    parts.push_back(child->to_webcc());
                }
                ctx.ss << "        " << generate_formatter_block(parts, "webcc::dom::set_inner_text(" + var + ", ") << "\n";
            }
        }

        if (!code.empty())
        {
            ctx.ss << "        webcc::dom::set_inner_text(" << var << ", " << code << ");\n";
        }

        if (!all_static && ctx.row)
        {
            std::string args;
            for (auto &child : children)
                args += (args.empty() ? "" : ", ") + child->to_webcc();
            ctx.row_bind(var, "text", "", children.size() == 1 ? children[0]->to_webcc() : "coi::string::concat(" + args + ")");
        }

        if (!all_static && !ctx.in_loop)
        {
            Binding b;
            b.element_id = my_id;
            b.type = "text";
            if (children.size() == 1)
            {
                b.expr = dynamic_cast<Expression *>(children[0].get());
            }
            std::string args;
            bool first = true;
            for (auto &child : children)
            {
                if (!first)
                    args += ", ";
                args += child->to_webcc();
                first = false;
            }
            b.value_code = (children.size() == 1) ? children[0]->to_webcc() : "coi::string::concat(" + args + ")";
            for (auto &child : children) {
                child->collect_dependencies(b.dependencies);
                child->collect_member_dependencies(b.member_dependencies);
            }
            ctx.bindings.push_back(b);
        }
    }
}

void HTMLElement::collect_dependencies(std::set<std::string> &deps)
{
    for (auto &attr : attributes)
    {
        // an event handler isn't shown: it runs when the event comes, reading what it needs then
        // (its arguments too), so what it reads doesn't redraw the element or the loop it's in
        if (attr.value && attr.name.rfind("on", 0) != 0)
            attr.value->collect_dependencies(deps);
    }
    for (auto &child : children)
    {
        child->collect_dependencies(deps);
    }
}

// Generate prop assignments for components inside loops (used in sync functions)
// loop_var_name passed to capture loop iterator in callback lambdas
static void generate_prop_update_code(std::stringstream &ss, ComponentInstantiation *comp,
                                      const std::string &inst_ref,
                                      const std::set<std::string> &method_names,
                                      const std::string &loop_var_name = "")
{
    for (auto &prop : comp->props)
    {
        std::string val = prop.value->to_webcc();
        std::string prefix = "            " + inst_ref + "." + cpp_name(prop.name) + " = ";

        if (prop.is_callback && !prop.callback_param_types.empty())
        {
            // Callback with params: generate lambda that forwards args
            std::string lambda_params = build_lambda_params_from_types(prop.callback_param_types);
            std::string forward_args = build_forward_args(prop.callback_param_types.size());
            ss << prefix << "[this](" << lambda_params << ") { return this->" << val << "(" << forward_args << "); };\n";
        }
        else if (method_names.count(prop.value->raw_name()) || prop.is_callback)
        {
            // No-param callback or method reference
            ss << prefix << no_arg_lambda(prop, val) << ";\n";
        }
        else if (prop.is_reference)
        {
            // Actual reference: pointer to variable
            ss << prefix << "&(" << val << ");\n";
            ss << "            " << inst_ref << "._update_" << prop.name << "();\n";
        }
        else
        {
            ss << prefix << val << ";\n";
            ss << "            " << inst_ref << "._update_" << prop.name << "();\n";
        }
    }
}

// ViewIfStatement
void ViewIfStatement::generate_code(ViewCodegenContext& ctx)
{

    // in a kept row: the condition is kept too, so an update knows the row has the same shape
    if (ctx.in_loop && ctx.row)
    {
        int k = (int)ctx.row->ifs.size();
        ctx.row->ifs.push_back({strip_outer_parens(condition->to_webcc()), ctx.row_if, ctx.row_then});
        ctx.ss << "        _row.f[" << k << "] = (" << strip_outer_parens(condition->to_webcc()) << ");\n";
        ctx.ss << "        if (_row.f[" << k << "]) {\n";
        ViewCodegenContext then_ctx = ctx;
        then_ctx.row_if = k;
        then_ctx.row_then = true;
        for (auto &child : then_children)
            generate_view_child(child.get(), then_ctx);
        if (!else_children.empty())
        {
            ctx.ss << "        } else {\n";
            ViewCodegenContext else_ctx = ctx;
            else_ctx.row_if = k;
            else_ctx.row_then = false;
            for (auto &child : else_children)
                generate_view_child(child.get(), else_ctx);
        }
        ctx.ss << "        }\n";
        return;
    }

    // Simple static if for nested loops
    if (ctx.in_loop || !ctx.if_regions || !ctx.if_counter)
    {
        ctx.ss << "        if (" << strip_outer_parens(condition->to_webcc()) << ") {\n";
        for (auto &child : then_children)
        {
            generate_view_child(child.get(), ctx);
        }
        if (!else_children.empty())
        {
            ctx.ss << "        } else {\n";
            for (auto &child : else_children)
            {
                generate_view_child(child.get(), ctx);
            }
        }
        ctx.ss << "        }\n";
        return;
    }

    // Reactive if/else
    int my_if_id = (*ctx.if_counter)++;
    if_id = my_if_id;

    IfRegion region;
    region.if_id = my_if_id;
    region.condition_code = condition->to_webcc();
    condition->collect_dependencies(region.dependencies);
    condition->collect_member_dependencies(region.member_dependencies);

    std::string if_parent = "_if_" + std::to_string(my_if_id) + "_parent";

    int counter_before_then = ctx.counter;
    int loop_id_before = ctx.loop_counter ? *ctx.loop_counter : 0;
    int if_id_before = *ctx.if_counter;
    std::map<std::string, int> comp_counters_before_then = ctx.component_counters;

    std::stringstream then_ss;
    HandleBlock then_handles;
    std::vector<Binding> then_bindings;
    ViewCodegenContext then_ctx{then_ss, if_parent, ctx.counter, ctx.event_handlers, then_bindings,
        ctx.component_counters, ctx.method_names, ctx.parent_component_name, false,
        ctx.loop_regions, ctx.loop_counter, ctx.if_regions, ctx.if_counter, ctx.loop_var_name, &then_handles};
    for (auto &child : then_children)
    {
        generate_view_child(child.get(), then_ctx);
    }
    std::string then_code = then_handles.wrap(then_ss.str());
    int counter_after_then = ctx.counter;
    int loop_id_after_then = ctx.loop_counter ? *ctx.loop_counter : 0;
    int if_id_after_then = *ctx.if_counter;

    for (int i = counter_before_then; i < counter_after_then; i++)
    {
        region.then_element_ids.push_back(i);
    }
    for (int i = loop_id_before; i < loop_id_after_then; i++)
    {
        region.then_loop_ids.push_back(i);
    }
    for (int i = if_id_before; i < if_id_after_then; i++)
    {
        region.then_if_ids.push_back(i);
    }
    for (auto &[comp_name, count] : ctx.component_counters)
    {
        int before = comp_counters_before_then.count(comp_name) ? comp_counters_before_then[comp_name] : 0;
        for (int i = before; i < count; i++)
        {
            region.then_components.push_back({comp_name, i});
        }
    }
    
    // Collect member references in then branch
    for (auto &child : then_children) {
        collect_member_refs(child.get(), region.then_member_refs);
    }

    region.then_creation_code = then_code;

    int counter_before_else = ctx.counter;
    int loop_id_before_else = ctx.loop_counter ? *ctx.loop_counter : 0;
    int if_id_before_else = *ctx.if_counter;
    std::map<std::string, int> comp_counters_before_else = ctx.component_counters;

    std::stringstream else_ss;
    HandleBlock else_handles;
    std::vector<Binding> else_bindings;
    ViewCodegenContext else_ctx{else_ss, if_parent, ctx.counter, ctx.event_handlers, else_bindings,
        ctx.component_counters, ctx.method_names, ctx.parent_component_name, false,
        ctx.loop_regions, ctx.loop_counter, ctx.if_regions, ctx.if_counter, ctx.loop_var_name, &else_handles};
    if (!else_children.empty())
    {
        for (auto &child : else_children)
        {
            generate_view_child(child.get(), else_ctx);
        }
    }
    std::string else_code = else_handles.wrap(else_ss.str());
    int counter_after_else = ctx.counter;
    int loop_id_after_else = ctx.loop_counter ? *ctx.loop_counter : 0;
    int if_id_after_else = *ctx.if_counter;

    for (int i = counter_before_else; i < counter_after_else; i++)
    {
        region.else_element_ids.push_back(i);
    }
    for (int i = loop_id_before_else; i < loop_id_after_else; i++)
    {
        region.else_loop_ids.push_back(i);
    }
    for (int i = if_id_before_else; i < if_id_after_else; i++)
    {
        region.else_if_ids.push_back(i);
    }
    for (auto &[comp_name, count] : ctx.component_counters)
    {
        int before = comp_counters_before_else.count(comp_name) ? comp_counters_before_else[comp_name] : 0;
        for (int i = before; i < count; i++)
        {
            region.else_components.push_back({comp_name, i});
        }
    }
    
    // Collect member references in else branch
    for (auto &child : else_children) {
        collect_member_refs(child.get(), region.else_member_refs);
    }

    // Transform creation code to use insert_before with anchor for _sync operations
    std::string if_anchor = "_if_" + std::to_string(my_if_id) + "_anchor";
    region.then_creation_code = transform_to_insert_before(then_code, if_parent, if_anchor);
    region.else_creation_code = transform_to_insert_before(else_code, if_parent, if_anchor);

    // Nested regions run first, so the first region to claim a binding is the
    // innermost one; outer regions only extend the chain.
    for (auto &b : then_bindings)
    {
        if (b.if_region_id < 0) { b.if_region_id = my_if_id; b.in_then_branch = true; }
        b.if_chain.push_back({my_if_id, true});
        ctx.bindings.push_back(b);
    }
    for (auto &b : else_bindings)
    {
        if (b.if_region_id < 0) { b.if_region_id = my_if_id; b.in_then_branch = false; }
        b.if_chain.push_back({my_if_id, false});
        ctx.bindings.push_back(b);
    }

    // Create anchor comment and append to parent
    ctx.ss << "        _if_" << my_if_id << "_parent = " << ctx.parent << ";\n";
    // Use deferred creation for comment anchors
    ctx.ss << "        _if_" << my_if_id << "_anchor = webcc::DOMElement(" << ctx.next_handle() << ");\n";
    ctx.ss << "        webcc::dom::create_comment_deferred(_if_" << my_if_id << "_anchor, \"coi-⚓\");\n";
    ctx.ss << "        if (" << strip_outer_parens(region.condition_code) << ") {\n";
    ctx.ss << "        _if_" << my_if_id << "_state = true;\n";
    // Use original append_child for initial render (before anchor is in DOM)
    ctx.ss << then_code;
    ctx.ss << "        } else {\n";
    ctx.ss << "        _if_" << my_if_id << "_state = false;\n";
    ctx.ss << else_code;
    ctx.ss << "        }\n";
    // Append anchor after the conditional content
    ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", _if_" << my_if_id << "_anchor);\n";

    ctx.if_regions->push_back(region);
}

void ViewIfStatement::collect_dependencies(std::set<std::string> &deps)
{
    condition->collect_dependencies(deps);
    for (auto &child : then_children)
        child->collect_dependencies(deps);
    for (auto &child : else_children)
        child->collect_dependencies(deps);
}

// ViewRawElement - <raw>{htmlString}</raw>
void ViewRawElement::generate_code(ViewCodegenContext& ctx)
{
    int my_id = ctx.counter++;
    std::string var;

    bool has_scoped_css = g_components_with_scoped_css.count(ctx.parent_component_name) > 0;

    if (ctx.in_loop)
    {
        var = "_el_" + std::to_string(my_id);
        ctx.ss << "        webcc::handle " << var << " = webcc::handle(" << ctx.next_handle() << ");\n";
        if (has_scoped_css) {
            ctx.ss << "        webcc::dom::create_element_deferred_scoped(" << var << ", \"span\", \"" << ctx.parent_component_name << "\");\n";
        } else {
            ctx.ss << "        webcc::dom::create_element_deferred(" << var << ", \"span\");\n";
        }
    }
    else
    {
        var = "_el[" + std::to_string(my_id) + "]";
        ctx.ss << "        " << var << " = webcc::DOMElement(" << ctx.next_handle() << ");\n";
        if (has_scoped_css) {
            ctx.ss << "        webcc::dom::create_element_deferred_scoped(" << var << ", \"span\", \"" << ctx.parent_component_name << "\");\n";
        } else {
            ctx.ss << "        webcc::dom::create_element_deferred(" << var << ", \"span\");\n";
        }
    }

    // Append to parent
    if (!ctx.parent.empty())
    {
        ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", " << var << ");\n";
    }

    // Build the HTML content from children and set via innerHTML
    std::string code;
    bool all_static = true;
    bool generated_inline = false;

    for (auto &child : children)
    {
        std::string c = child->to_webcc();
        if (!(c.size() >= 2 && c.front() == '"' && c.back() == '"'))
        {
            all_static = false;
            break;
        }
    }

    if (children.size() == 1 && all_static)
    {
        code = children[0]->to_webcc();
    }
    else if (children.size() == 1 && !all_static)
    {
        generated_inline = true;
        std::vector<std::string> parts = {children[0]->to_webcc()};
        ctx.ss << "        " << generate_formatter_block(parts, "webcc::dom::set_inner_html(" + var + ", ") << "\n";
    }
    else if (children.size() > 1)
    {
        if (all_static)
        {
            std::string args;
            bool first = true;
            for (auto &child : children)
            {
                if (!first)
                    args += ", ";
                args += child->to_webcc();
                first = false;
            }
            code = "coi::string::concat(" + args + ")";
        }
        else
        {
            generated_inline = true;
            std::vector<std::string> parts;
            for (auto &child : children)
            {
                parts.push_back(child->to_webcc());
            }
            ctx.ss << "        " << generate_formatter_block(parts, "webcc::dom::set_inner_html(" + var + ", ") << "\n";
        }
    }

    if (!code.empty())
    {
        ctx.ss << "        webcc::dom::set_inner_html(" << var << ", " << code << ");\n";
    }

    // Create reactive binding for dynamic content
    if (!all_static && ctx.row)
    {
        std::string args;
        for (auto &child : children)
            args += (args.empty() ? "" : ", ") + child->to_webcc();
        ctx.row_bind(var, "html", "", children.size() == 1 ? children[0]->to_webcc() : "coi::string::concat(" + args + ")");
    }

    if (!all_static && !ctx.in_loop)
    {
        Binding b;
        b.element_id = my_id;
        b.type = "html";  // Use "html" type so update code uses set_inner_html
        if (children.size() == 1)
        {
            b.expr = dynamic_cast<Expression *>(children[0].get());
        }
        std::string args;
        bool first = true;
        for (auto &child : children)
        {
            if (!first)
                args += ", ";
            args += child->to_webcc();
            first = false;
        }
        b.value_code = (children.size() == 1) ? children[0]->to_webcc() : "coi::string::concat(" + args + ")";
        for (auto &child : children) {
            child->collect_dependencies(b.dependencies);
            child->collect_member_dependencies(b.member_dependencies);
        }
        ctx.bindings.push_back(b);
    }
}

void ViewRawElement::collect_dependencies(std::set<std::string> &deps)
{
    for (auto &child : children)
    {
        child->collect_dependencies(deps);
    }
}

// ViewForRangeStatement
// a loop inside a kept row: a list of the row's own (_row.sN), its rows kept the same way and
// synced when the row updates. Not when it stands at the row's top (its rows would sit beside the
// row's own nodes, out of reach of a rebuild of the row) or its body doesn't start with an
// element (a keyed one: is one element): then the row is built again on every sync
static bool row_sub_loop(ViewCodegenContext &ctx, bool keyed, const std::string &var_name,
                         std::vector<std::unique_ptr<ASTNode>> &children, const std::function<void(RowPlan &)> &fill)
{
    if (ctx.parent == "_sp" || children.empty() || !dynamic_cast<HTMLElement *>(children[0].get()))
        return false;
    if (keyed && children.size() != 1)
        return false;
    int k = (int)ctx.row->subs.size();
    auto sub = std::make_shared<RowPlan>();
    sub->name = ctx.row->name + "_s" + std::to_string(k);
    sub->var = var_name;
    sub->keyed = keyed;
    sub->rebind = keyed;
    fill(*sub);

    std::stringstream body;
    HandleBlock body_handles;
    int root_id = ctx.counter;
    ViewCodegenContext bctx = ctx.for_loop(body, body_handles, "_sp", var_name);
    bctx.row = sub.get();
    for (auto &child : children)
        generate_view_child(child.get(), bctx);
    sub->root_var = "_el_" + std::to_string(root_id);
    sub->make_code = "int32_t _span_lo = webcc::deferred_handle_counter();\n" + body_handles.wrap(body.str()) +
                     "coi_note_span(" + sub->root_var + ", _span_lo);\n";
    ctx.row->subs.push_back({sub, ctx.row_if, ctx.row_then});

    // where the loop stands in the row: its anchor, then its rows (the loop variables around it
    // go along: the inner rows' code may read them)
    std::string anchor = "_sub_anchor_" + std::to_string(ctx.counter++);
    std::string args;
    for (size_t at = 0; at <= ctx.loop_var_name.size();)
    {
        size_t comma = ctx.loop_var_name.find(", ", at);
        args += ", " + cpp_name(ctx.loop_var_name.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
        if (comma == std::string::npos) break;
        at = comma + 2;
    }
    ctx.ss << "        webcc::handle " << anchor << " = webcc::handle(" << ctx.next_handle() << ");\n";
    ctx.ss << "        webcc::dom::create_text_node_deferred(" << anchor << ", \"\");\n";
    ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", " << anchor << ");\n";
    ctx.ss << "        _row.s" << k << "_parent = " << ctx.parent << ";\n";
    ctx.ss << "        _row.s" << k << "_anchor = " << anchor << ";\n";
    ctx.ss << "        " << sub->name << "_sync(_row" << args << ");\n";
    return true;
}

void ViewForRangeStatement::generate_code(ViewCodegenContext& ctx)
{

    if (ctx.in_loop || !ctx.loop_regions || !ctx.loop_counter)
    {
        if (ctx.row && row_sub_loop(ctx, false, var_name, children, [&](RowPlan &p) {
                p.start_expr = start->to_webcc();
                p.end_expr = end->to_webcc();
            }))
            return;
        if (ctx.row) ctx.row->rebuild = true;
        ctx.ss << "        for (int " << cpp_name(var_name) << " = " << start->to_webcc() << "; "
           << cpp_name(var_name) << " < " << end->to_webcc() << "; " << cpp_name(var_name) << "++) {\n";
        std::stringstream body_ss;
        HandleBlock body_handles;
        for (auto &child : children)
        {
            auto loop_ctx = ctx.for_loop(body_ss, body_handles, ctx.parent, var_name);
            generate_view_child(child.get(), loop_ctx);
        }
        ctx.ss << body_handles.wrap(body_ss.str());
        ctx.ss << "        }\n";
        return;
    }

    int my_loop_id = (*ctx.loop_counter)++;
    loop_id = my_loop_id;

    LoopRegion region;
    region.loop_id = my_loop_id;
    region.parent_element = ctx.parent;
    region.start_expr = start->to_webcc();
    region.end_expr = end->to_webcc();
    region.var_name = var_name;

    start->collect_dependencies(region.dependencies);
    end->collect_dependencies(region.dependencies);
    for (auto &child : children)
        child->collect_dependencies(region.dependencies);
    region.dependencies.erase(var_name);

    ComponentInstantiation *loop_component = nullptr;
    HTMLElement *loop_html_element = nullptr;
    for (auto &child : children)
    {
        if (auto comp = dynamic_cast<ComponentInstantiation *>(child.get()))
        {
            region.component_type = qualified_name(comp->module_prefix, comp->component_name);
            loop_component = comp;
            break;
        }
        if (auto el = dynamic_cast<HTMLElement *>(child.get()))
        {
            loop_html_element = el;
            region.is_html_loop = true;
            break;
        }
    }
    // a nested <for> as the body is supported; an <if> (or text only) is not
    if (!loop_component && !loop_html_element)
    {
        bool has_if = false;
        for (auto &child : children)
            if (dynamic_cast<ViewIfStatement *>(child.get())) has_if = true;
        if (has_if)
        {
            ErrorHandler::type_error("A <for> body cannot start with an <if>: wrap the loop body in an element (e.g. a <div>)", line);
            exit(1);
        }
    }

    std::string loop_parent_var = "_loop_" + std::to_string(my_loop_id) + "_parent";
    std::stringstream item_ss;
    HandleBlock item_handles;
    int temp_counter = ctx.counter;
    std::map<std::string, int> temp_comp_counters = ctx.component_counters;
    int root_element_id = temp_counter;

    ViewCodegenContext item_ctx{item_ss, region.is_html_loop ? "_sp" : loop_parent_var, temp_counter, ctx.event_handlers, ctx.bindings,
        temp_comp_counters, ctx.method_names, ctx.parent_component_name, true,
        nullptr, nullptr, nullptr, nullptr, var_name, &item_handles};
    // rows of elements are kept between syncs and updated where their values changed
    if (region.is_html_loop)
    {
        region.row = std::make_shared<RowPlan>();
        region.row->name = "_loop_" + std::to_string(my_loop_id);
        region.row->var = var_name;
        region.row->start_expr = region.start_expr;
        region.row->end_expr = region.end_expr;
        item_ctx.row = region.row.get();
    }
    for (auto &child : children)
    {
        generate_view_child(child.get(), item_ctx);
    }
    region.item_creation_code = item_handles.wrap(item_ss.str());

    if (region.is_html_loop && loop_html_element)
    {
        region.root_element_var = "_el_" + std::to_string(root_element_id);
        // note the item's handle span, so removing it forgets the handlers of nested elements too
        std::string lo = "_span_lo_" + std::to_string(my_loop_id);
        region.item_creation_code = "int32_t " + lo + " = webcc::deferred_handle_counter();\n" + region.item_creation_code +
            "coi_note_span(" + region.root_element_var + ", " + lo + ");\n";
    }
    if (region.row)
    {
        region.row->make_code = region.item_creation_code;
        region.row->root_var = region.root_element_var;
    }

    // Generate item update code
    if (loop_component && !region.component_type.empty())
    {
        std::stringstream update_ss;
        std::string vec_name = "_loop_" + region.component_type + "s";
        std::string inst_ref = vec_name + "[" + cpp_name(var_name) + "]";
        generate_prop_update_code(update_ss, loop_component, inst_ref, ctx.method_names, var_name);
        region.item_update_code = update_ss.str();
    }

    ctx.loop_regions->push_back(region);

    ctx.ss << "        _loop_" << my_loop_id << "_parent = " << ctx.parent << ";\n";
    // Create anchor element to maintain DOM position during re-syncs
    ctx.ss << "        _loop_" << my_loop_id << "_anchor = webcc::handle(" << ctx.next_handle() << ");\n";
    ctx.ss << "        webcc::dom::create_text_node_deferred(_loop_" << my_loop_id << "_anchor, \"\");\n";
    ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", _loop_" << my_loop_id << "_anchor);\n";
    ctx.ss << "        _sync_loop_" << my_loop_id << "();\n";
}

void ViewForRangeStatement::collect_dependencies(std::set<std::string> &deps)
{
    start->collect_dependencies(deps);
    end->collect_dependencies(deps);
    for (auto &child : children)
        child->collect_dependencies(deps);
}

// ViewForEachStatement
void ViewForEachStatement::generate_code(ViewCodegenContext& ctx)
{

    if (ctx.in_loop || !key_expr || !ctx.loop_regions || !ctx.loop_counter)
    {
        if (ctx.row && key_expr && row_sub_loop(ctx, true, var_name, children, [&](RowPlan &p) {
                p.iterable_expr = iterable->to_webcc();
                p.key_expr = key_expr->to_webcc();
            }))
            return;
        if (ctx.row) ctx.row->rebuild = true;
        ctx.ss << "        for (auto& " << cpp_name(var_name) << " : " << iterable->to_webcc() << ") {\n";
        std::stringstream body_ss;
        HandleBlock body_handles;
        for (auto &child : children)
        {
            auto loop_ctx = ctx.for_loop(body_ss, body_handles, ctx.parent, var_name);
            generate_view_child(child.get(), loop_ctx);
        }
        ctx.ss << body_handles.wrap(body_ss.str());
        ctx.ss << "        }\n";
        return;
    }

    int my_loop_id = (*ctx.loop_counter)++;
    loop_id = my_loop_id;

    LoopRegion region;
    region.loop_id = my_loop_id;
    region.parent_element = ctx.parent;
    region.is_keyed = true;
    region.is_only_child = is_only_child;
    region.key_expr = key_expr->to_webcc();
    region.var_name = var_name;
    region.iterable_expr = iterable->to_webcc();
    region.iterable_raw = iterable->raw_name();

    // the body's values too (class={p.id == active}), not just the array
    collect_dependencies(region.dependencies);
    region.dependencies.erase(var_name);

    ComponentInstantiation *loop_component = nullptr;
    HTMLElement *loop_html_element = nullptr;
    for (auto &child : children)
    {
        if (auto comp = dynamic_cast<ComponentInstantiation *>(child.get()))
        {
            region.component_type = qualified_name(comp->module_prefix, comp->component_name);
            // Check if this is a member reference loop (e.g., <row/> where row is loop var)
            if (comp->is_member_reference && comp->member_name == var_name)
            {
                region.is_member_ref_loop = true;
            }
            loop_component = comp;
            break;
        }
        if (auto el = dynamic_cast<HTMLElement *>(child.get()))
        {
            loop_html_element = el;
            region.is_html_loop = true;
            break;
        }
    }
    // the body is one element or component (a nested <for> works too): the keyed sync moves and
    // removes rows by that one root, so an <if> or a second element beside it has no row to belong to
    int roots = 0;
    bool has_if = false;
    for (auto &child : children)
    {
        if (dynamic_cast<ViewIfStatement *>(child.get())) has_if = true;
        if (dynamic_cast<HTMLElement *>(child.get()) || dynamic_cast<ComponentInstantiation *>(child.get()) ||
            dynamic_cast<ViewIfStatement *>(child.get()) || dynamic_cast<ViewForEachStatement *>(child.get()) ||
            dynamic_cast<ViewForRangeStatement *>(child.get()))
            roots++;
    }
    if (roots > 1 || (has_if && !loop_component && !loop_html_element))
    {
        ErrorHandler::type_error("A keyed <for> body is one element: put an <if> or a second element inside it (e.g. wrap the body in a <div>)", line);
        exit(1);
    }

    std::string loop_parent_var = "_loop_" + std::to_string(my_loop_id) + "_parent";
    std::stringstream item_ss;
    HandleBlock item_handles;
    int temp_counter = ctx.counter;
    std::map<std::string, int> temp_comp_counters = ctx.component_counters;
    int root_element_id = temp_counter;

    ViewCodegenContext item_ctx{item_ss, region.is_html_loop ? "_sp" : loop_parent_var, temp_counter, ctx.event_handlers, ctx.bindings,
        temp_comp_counters, ctx.method_names, ctx.parent_component_name, true,
        nullptr, nullptr, nullptr, nullptr, var_name, &item_handles};
    // rows of elements are kept between syncs, matched by key; a kept row's item may be another
    // value, so its handlers (which hold the item) are set again on an update
    if (region.is_html_loop)
    {
        region.row = std::make_shared<RowPlan>();
        region.row->name = "_loop_" + std::to_string(my_loop_id);
        region.row->var = var_name;
        region.row->keyed = true;
        region.row->rebind = true;
        region.row->iterable_expr = region.iterable_expr;
        region.row->key_expr = region.key_expr;
        item_ctx.row = region.row.get();
    }
    for (auto &child : children)
    {
        generate_view_child(child.get(), item_ctx);
    }
    region.item_creation_code = item_handles.wrap(item_ss.str());

    if (region.is_html_loop && loop_html_element)
    {
        region.root_element_var = "_el_" + std::to_string(root_element_id);
        // note the item's handle span, so removing it forgets the handlers of nested elements too
        std::string lo = "_span_lo_" + std::to_string(my_loop_id);
        region.item_creation_code = "int32_t " + lo + " = webcc::deferred_handle_counter();\n" + region.item_creation_code +
            "coi_note_span(" + region.root_element_var + ", " + lo + ");\n";
    }
    if (region.row)
    {
        region.row->make_code = region.item_creation_code;
        region.row->root_var = region.root_element_var;
    }

    // Generate item update code
    if (loop_component && !region.component_type.empty())
    {
        std::stringstream update_ss;
        // the row's instance is bound as _inst by the keyed sync
        generate_prop_update_code(update_ss, loop_component, "_inst", ctx.method_names, var_name);
        region.item_update_code = update_ss.str();
    }

    region.key_type = "int";

    ctx.loop_regions->push_back(region);

    ctx.ss << "        _loop_" << my_loop_id << "_parent = " << ctx.parent << ";\n";
    // Create anchor element to maintain DOM position during re-syncs
    ctx.ss << "        _loop_" << my_loop_id << "_anchor = webcc::handle(" << ctx.next_handle() << ");\n";
    ctx.ss << "        webcc::dom::create_text_node_deferred(_loop_" << my_loop_id << "_anchor, \"\");\n";
    ctx.ss << "        webcc::dom::append_child(" << ctx.parent << ", _loop_" << my_loop_id << "_anchor);\n";
    ctx.ss << "        _sync_loop_" << my_loop_id << "();\n";
}

void ViewForEachStatement::collect_dependencies(std::set<std::string> &deps)
{
    iterable->collect_dependencies(deps);
    if (key_expr)
        key_expr->collect_dependencies(deps);
    for (auto &child : children)
        child->collect_dependencies(deps);
}
