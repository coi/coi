#include <algorithm>
#include "../../codegen/codegen_utils.h"
#include "defs/def_parser.h"
#include "component.h"

// Resolve a component reference as it appears at a use site (a view child key
// like "Button" or "TurboUI_Button", a state type like "Store" or
// "Turbo::Store", a route target) to the canonical qualified component name
// used as the key of session.component_info and session.components_with_tick.
// Returns "" if the name does not refer to a component (e.g. a pod type).
std::string resolve_component_qname(const CompilerSession &session,
                                           const std::string &module_name,
                                           std::string name)
{
    size_t dcolon = name.find("::");
    if (dcolon != std::string::npos)
        name = name.substr(0, dcolon) + "_" + name.substr(dcolon + 2);
    if (session.component_info.count(name))
        return name;
    std::string same_module = qualified_name(module_name, name);
    if (session.component_info.count(same_module))
        return same_module;
    return "";
}

void emit_component_lifecycle_methods(std::stringstream &ss,
                                      CompilerSession &session,
                                      const Component &component,
                                      const EventMasks &masks,
                                      const std::vector<IfRegion> &if_regions,
                                      int element_count,
                                      const std::map<std::string, int> &component_members,
                                      const std::set<std::string> &loop_component_types)
{
    auto emit_listen_unregistration = [&]() {
        for (size_t i = 0; i < component.listen_entries.size(); ++i)
        {
            const auto &entry = component.listen_entries[i];
            std::string target_expr = entry.target_is_reference ? ("(*" + cpp_name(entry.target_name) + ")") : cpp_name(entry.target_name);
            ss << "        if (_listen_reg_" << i << " != 0) {\n";
            ss << "            " << target_expr << "._remove_listener_" << entry.signal_name << "(_listen_reg_" << i << ");\n";
            ss << "            _listen_reg_" << i << " = 0;\n";
            ss << "        }\n";
        }
    };

    // @cleanup on owned handle members
    auto emit_member_cleanup = [&]() {
        for (const auto &var : component.state)
        {
            if (!var || var->is_reference)
                continue;
            std::string type = var->type;
            std::string cleanup;
            while (!type.empty())
            {
                const TypeDef *td = DefSchema::instance().lookup_type(type);
                if (!td)
                    break;
                if (!td->cleanup.empty()) { cleanup = td->cleanup; break; }
                type = td->extends;
            }
            if (cleanup.empty())
                continue;
            ss << "        if (" << cpp_name(var->name) << ".is_valid()) { webcc::" << cleanup << "(" << cpp_name(var->name) << "); }\n";
        }
    };

    // Destroy method
    ss << "    void _destroy(bool _skip_dom = false) {\n";
    // Idempotent: parents destroy every child they hold, whether or not that
    // child was mounted (or was already torn down by an if-region toggle).
    // One never mounted (a member kept for its methods, never shown) still
    // goes: its callbacks, timers and sockets would call into freed memory.
    // Only the DOM part needs a view
    ss << "        if (_coi_gone) return;\n";
    ss << "        _coi_gone = true;\n";
    ss << "        bool _mounted = _coi_alive;\n";
    ss << "        _coi_alive = false;\n";
    // the unmount block first: handlers, timers and sockets are still there for it
    for (const auto &m : component.methods)
        if (m.name == "unmount")
            ss << "        if (_mounted) _user_unmount();\n";
    // every handler / fetch callback this component registered
    ss << "        coi_forget_owner(this);\n";
    ss << "        if (_coi_page_key) coi_forget_handle(webcc::handle(_coi_page_key));\n";
    // children own their own entries: view children, loop items, mounted members
    for (auto const &[comp_name, count] : component_members)
        for (int i = 0; i < count; ++i)
            ss << "        " << comp_name << "_" << i << "._destroy(_skip_dom);\n";
    for (const auto &comp_name : loop_component_types)
        ss << "        for (int _i = 0; _i < (int)_loop_" << comp_name << "s.size(); _i++) _loop_" << comp_name << "s[_i]._destroy(_skip_dom);\n";
    for (const auto &var : component.state)
    {
        if (var->is_reference)
            continue;
        std::string t = var->type;
        bool is_vec = t.size() > 2 && t.compare(t.size() - 2, 2, "[]") == 0;
        if (is_vec)
            t = t.substr(0, t.size() - 2);
        if (resolve_component_qname(session, component.module_name, t).empty())
            continue;
        if (is_vec)
            ss << "        for (int _i = 0; _i < (int)" << cpp_name(var->name) << ".size(); _i++) " << cpp_name(var->name) << "[_i]._destroy(_skip_dom);\n";
        else
            ss << "        " << cpp_name(var->name) << "._destroy(_skip_dom);\n";
    }

    // Collect all elements that are conditionally created in if/else regions
    std::set<int> conditional_els;
    for (const auto &region : if_regions)
    {
        for (int el_id : region.then_element_ids)
            conditional_els.insert(el_id);
        for (int el_id : region.else_element_ids)
            conditional_els.insert(el_id);
    }

    auto emit_remove_handlers_for_element = [&](int el_id, const std::string &indent, const std::string &condition = "") {
        for (const auto &spec : get_event_specs())
        {
            if (!event_mask_test(masks, spec.type, el_id))
            {
                continue;
            }
            ss << indent;
            if (!condition.empty())
            {
                ss << "if (" << condition << ") ";
            }
            ss << spec.dispatcher_name << ".remove(_el[" << el_id << "]);\n";
        }
    };

    auto emit_remove_handlers_loop = [&](const std::string &indent) {
        for (const auto &spec : get_event_specs())
        {
            if (!has_event_mask(masks, spec.type))
            {
                continue;
            }
            ss << indent << "for (int i = 0; i < " << element_count << "; i++) if ("
               << get_event_mask_name(spec.type) << "[i >> 6] & (1ULL << (i & 63))) " << spec.dispatcher_name << ".remove(_el[i]);\n";
        }
    };

    // Determine if the view has if/else regions that control root elements
    // If so, we need to conditionally remove elements based on _if_N_state
    std::set<int> then_els, else_els;
    int root_if_id = -1;
    for (const auto &region : if_regions)
    {
        // Check if this if region contains root-level elements (_el[0] or similar low indices)
        for (int el_id : region.then_element_ids)
        {
            then_els.insert(el_id);
            if (el_id == 0)
                root_if_id = region.if_id;
        }
        for (int el_id : region.else_element_ids)
        {
            else_els.insert(el_id);
            if (root_if_id < 0)
            {
                // Check if first else element could be a root
                for (int tel_id : region.then_element_ids)
                {
                    if (tel_id == 0)
                    {
                        root_if_id = region.if_id;
                        break;
                    }
                }
            }
        }
    }

    ss << "        if (_mounted) {\n";
    // If we have if/else at root level, generate conditional destroy
    if (root_if_id >= 0 && !if_regions.empty())
    {
        // Find the root if region
        const IfRegion *root_region = nullptr;
        for (const auto &region : if_regions)
        {
            if (region.if_id == root_if_id)
            {
                root_region = &region;
                break;
            }
        }

        if (root_region)
        {
            // Remove event handlers conditionally based on which branch is active
            ss << "        if (_if_" << root_if_id << "_state) {\n";
            // Remove handlers for then-branch elements
            for (int el_id : root_region->then_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            // Remove the then-branch root element
            if (!root_region->then_element_ids.empty())
            {
                ss << "            webcc::dom::remove_element(_el[" << root_region->then_element_ids[0] << "]);\n";
            }
            ss << "        } else {\n";
            // Remove handlers for else-branch elements
            for (int el_id : root_region->else_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            // Remove the else-branch root element
            if (!root_region->else_element_ids.empty())
            {
                ss << "            webcc::dom::remove_element(_el[" << root_region->else_element_ids[0] << "]);\n";
            }
            ss << "        }\n";
        }
    }
    else if (!conditional_els.empty())
    {
        // Has if/else regions but not at root level - need conditional cleanup
        // First remove unconditional element handlers
        for (int i = 0; i < element_count; ++i)
        {
            if (conditional_els.count(i))
                continue; // Skip conditional elements
            emit_remove_handlers_for_element(i, "        ");
        }
        // Now handle each if region's conditional elements
        for (const auto &region : if_regions)
        {
            ss << "        if (_if_" << region.if_id << "_state) {\n";
            for (int el_id : region.then_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            ss << "        } else {\n";
            for (int el_id : region.else_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            ss << "        }\n";
        }
        // Remove root element (which removes all children)
        if (element_count > 0)
        {
            ss << "        if (!_skip_dom) webcc::dom::remove_element(_el[0]);\n";
        }
    }
    else
    {
        // No if/else regions at all, use the original simple approach
        emit_remove_handlers_loop("        ");
        if (element_count > 0)
        {
            ss << "        if (!_skip_dom) webcc::dom::remove_element(_el[0]);\n";
        }
    }
    ss << "        }\n";
    // Cleanup route components
    if (component.router)
    {
        for (size_t i = 0; i < component.router->routes.size(); ++i)
        {
            ss << "        if (_route_" << i << ") { _route_" << i << "->_destroy(); delete _route_" << i << "; }\n";
        }
    }

    // Unregister signal listeners bound via listen { ... }
    emit_listen_unregistration();

    emit_member_cleanup();

    ss << "    }\n";

    // Remove view method - removes DOM elements but keeps component state intact
    // Used for member references inside if-statements that toggle visibility
    // skip_dom_removal: if true, only unregisters handlers (caller will bulk-clear DOM)
    ss << "    void _remove_view(bool skip_dom_removal = false) {\n";

    // Never rendered (e.g. a member component inside a region whose condition
    // was never true): nothing to remove, no handlers to unregister, and the
    // el/anchor handles are still invalid, so removing would warn JS-side.
    if (root_if_id >= 0 && !if_regions.empty())
        ss << "        if (!_if_" << root_if_id << "_anchor.is_valid()) return;\n";
    else if (element_count > 0)
        ss << "        if (!_el[0].is_valid()) return;\n";
    ss << "        if (_coi_page_key) coi_forget_handle(webcc::handle(_coi_page_key));\n";

    // If we have if/else at root level, handle both branches
    if (root_if_id >= 0 && !if_regions.empty())
    {
        const IfRegion *root_region = nullptr;
        for (const auto &region : if_regions)
        {
            if (region.if_id == root_if_id)
            {
                root_region = &region;
                break;
            }
        }
        if (root_region)
        {
            ss << "        if (_if_" << root_if_id << "_state) {\n";
            // Remove handlers for then-branch elements
            for (int el_id : root_region->then_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            // Remove the then-branch root element
            if (!root_region->then_element_ids.empty())
            {
                ss << "            if (!skip_dom_removal) webcc::dom::remove_element(_el[" << root_region->then_element_ids[0] << "]);\n";
            }
            ss << "        } else {\n";
            // Remove handlers for else-branch elements
            for (int el_id : root_region->else_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            // Remove the else-branch root element
            if (!root_region->else_element_ids.empty())
            {
                ss << "            if (!skip_dom_removal) webcc::dom::remove_element(_el[" << root_region->else_element_ids[0] << "]);\n";
            }
            ss << "        }\n";
            // Also remove the anchor
            ss << "        if (!skip_dom_removal) webcc::dom::remove_element(_if_" << root_if_id << "_anchor);\n";
        }
    }
    else if (!conditional_els.empty())
    {
        // Has if/else regions but not at root level - need conditional cleanup
        // First remove unconditional element handlers
        for (int i = 0; i < element_count; ++i)
        {
            if (conditional_els.count(i))
                continue; // Skip conditional elements
            emit_remove_handlers_for_element(i, "        ");
        }
        // Now handle each if region's conditional elements
        for (const auto &region : if_regions)
        {
            ss << "        if (_if_" << region.if_id << "_state) {\n";
            for (int el_id : region.then_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            ss << "        } else {\n";
            for (int el_id : region.else_element_ids)
            {
                emit_remove_handlers_for_element(el_id, "            ");
            }
            ss << "        }\n";
        }
        // Remove child component views recursively
        for (auto const &[comp_name, count] : component_members)
        {
            for (int i = 0; i < count; ++i)
            {
                ss << "        " << comp_name << "_" << i << "._remove_view(skip_dom_removal);\n";
            }
        }
        // Remove root element (which removes all children)
        if (element_count > 0)
        {
            ss << "        if (!skip_dom_removal) webcc::dom::remove_element(_el[0]);\n";
        }
    }
    else
    {
        // No if/else regions at all, use the original simple approach
        // Remove all event handlers
        emit_remove_handlers_loop("        ");
        // Remove child component views recursively
        for (auto const &[comp_name, count] : component_members)
        {
            for (int i = 0; i < count; ++i)
            {
                ss << "        " << comp_name << "_" << i << "._remove_view(skip_dom_removal);\n";
            }
        }
        // Remove root element (which removes all children)
        if (element_count > 0)
        {
            ss << "        if (!skip_dom_removal) webcc::dom::remove_element(_el[0]);\n";
        }
    }
    ss << "    }\n";

    // _move_view: the view's elements, as they are, moved in front of `before` (a sorted array of
    // components puts its items in the new order with it). An if/else at the root brings its anchor
    ss << "    void _move_view(webcc::handle parent, webcc::handle before) {\n";
    ss << "        webcc::handle _r = _get_root_element();\n";
    ss << "        if (_r.is_valid() && (int32_t)_r != 0) webcc::dom::move_before(parent, _r, before);   // 0: no element of its own\n";
    if (root_if_id >= 0)
        ss << "        if (_if_" << root_if_id << "_anchor.is_valid()) webcc::dom::move_before(parent, _if_" << root_if_id << "_anchor, before);\n";
    ss << "    }\n";

    // _get_root_element method - returns the root DOM element for this component
    // Handles if/else at root level by checking _if_X_state
    ss << "    webcc::handle _get_root_element() {\n";
    if (root_if_id >= 0)
    {
        // Has if/else at root level
        auto &root_region = if_regions[root_if_id];
        ss << "        if (_if_" << root_if_id << "_state) {\n";
        if (!root_region.then_element_ids.empty())
        {
            ss << "            return _el[" << root_region.then_element_ids[0] << "];\n";
        }
        else
        {
            ss << "            return webcc::handle{0};\n";
        }
        ss << "        } else {\n";
        if (!root_region.else_element_ids.empty())
        {
            ss << "            return _el[" << root_region.else_element_ids[0] << "];\n";
        }
        else
        {
            ss << "            return webcc::handle{0};\n";
        }
        ss << "        }\n";
    }
    else
    {
        // No if/else at root, just return _el[0]
        auto *child = component.render_roots.size() == 1 ? dynamic_cast<ComponentInstantiation *>(component.render_roots[0].get()) : nullptr;
        if (element_count > 0)
        {
            ss << "        return _el[0];\n";
        }
        else if (child)
        {
            // the view is one child component: its root is ours
            std::string inst = child->is_member_reference ? cpp_name(child->member_name)
                                                          : qualified_name(child->module_prefix, child->component_name) + "_0";
            ss << "        return " << inst << "._get_root_element();\n";
        }
        else
        {
            ss << "        return webcc::handle{0};\n";
        }
    }
    ss << "    }\n";

    // Tick method
    bool has_user_tick = false;
    bool user_tick_has_args = false;
    for (auto &m : component.methods)
        if (m.name == "tick")
        {
            has_user_tick = true;
            if (!m.params.empty())
                user_tick_has_args = true;
        }

    // Whether a component reference at a use site resolves to a component that
    // emitted a tick method. Topological sort guarantees children (view,
    // state-member, and route dependencies alike) are emitted before their
    // parents, so components_with_tick is complete for every name checked here.
    auto ticks = [&](const std::string &name) {
        std::string qname = resolve_component_qname(session, component.module_name, name);
        return !qname.empty() && session.components_with_tick.count(qname) > 0;
    };

    bool has_child_with_tick = false;
    for (auto const &[comp_name, count] : component_members)
    {
        if (ticks(comp_name))
        {
            has_child_with_tick = true;
            break;
        }
    }

    // Component-typed state members (e.g. a logic-only Store, or a member
    // mounted via <{name}/>) never appear in component_members, which only
    // covers components instantiated directly in the view, so collect them
    // here or they would never receive tick. Reference members are skipped:
    // the component that owns them forwards tick to them.
    std::vector<const VarDeclaration *> tickable_state_members;
    for (const auto &var : component.state)
    {
        if (var->is_reference)
            continue;
        std::string base_type = var->type;
        if (base_type.ends_with("[]"))
            base_type = base_type.substr(0, base_type.size() - 2);
        if (ticks(base_type))
            tickable_state_members.push_back(var.get());
    }

    // Router-mounted pages are dynamic children too: if any route target has a
    // tick, this component must forward tick to the active route. Only one
    // _route_N is non-null at a time (see _sync_route), so the guarded forward
    // below hits exactly the mounted page.
    bool has_route_with_tick = false;
    if (component.router)
    {
        for (auto const &route : component.router->routes)
        {
            if (ticks(qualified_name(route.module_name, route.component_name)))
            {
                has_route_with_tick = true;
                break;
            }
        }
    }

    bool needs_tick = has_user_tick || has_child_with_tick || has_route_with_tick ||
                      !tickable_state_members.empty();
    if (needs_tick)
    {
        session.components_with_tick.insert(qualified_name(component.module_name, component.name));
        ss << "    void tick(double dt) {\n";

        if (has_user_tick)
        {
            if (user_tick_has_args)
                ss << "        _user_tick(dt);\n";
            else
                ss << "        _user_tick();\n";
        }

        for (auto const &[comp_name, count] : component_members)
        {
            if (ticks(comp_name))
            {
                for (int i = 0; i < count; ++i)
                {
                    // a child in an <if> ticks only while its branch is shown
                    std::string guard;
                    std::pair<std::string, int> inst{comp_name, i};
                    for (const auto &region : if_regions)
                    {
                        bool in_then = std::find(region.then_components.begin(), region.then_components.end(), inst) != region.then_components.end();
                        bool in_else = std::find(region.else_components.begin(), region.else_components.end(), inst) != region.else_components.end();
                        if (!in_then && !in_else)
                            continue;
                        guard += (guard.empty() ? "" : " && ") + std::string(in_then ? "" : "!") + "_if_" + std::to_string(region.if_id) + "_state";
                    }
                    ss << "        ";
                    if (!guard.empty())
                        ss << "if (" << guard << ") ";
                    ss << comp_name << "_" << i << ".tick(dt);\n";
                }
            }
        }

        for (const auto *var : tickable_state_members)
        {
            if (var->type.ends_with("[]"))
                ss << "        for (auto &_c : " << cpp_name(var->name) << ") _c.tick(dt);\n";
            else
                ss << "        " << cpp_name(var->name) << ".tick(dt);\n";
        }

        // Forward tick to the currently-mounted route page. Route pages are heap
        // pointers, so guard on non-null (inactive routes are nullptr).
        if (component.router)
        {
            for (size_t i = 0; i < component.router->routes.size(); ++i)
            {
                const auto &route = component.router->routes[i];
                if (ticks(qualified_name(route.module_name, route.component_name)))
                {
                    ss << "        if (_route_" << i << ") _route_" << i << "->tick(dt);\n";
                }
            }
        }
        ss << "    }\n";
    }
}
