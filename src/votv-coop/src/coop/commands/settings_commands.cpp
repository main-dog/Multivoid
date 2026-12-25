// coop/commands/settings_commands.cpp -- see coop/commands/settings_commands.h.
//
// A credential is answered before the lookup: a value typed into a command line travels, is
// echoed in the reply and stays in the chat history, which a password must not. Every other word
// that names no server-scope row is answered "No server setting is named <word>.".

#include "coop/commands/settings_commands.h"

#include "coop/commands/action_source.h"
#include "coop/commands/command_dispatcher.h"

#include <string>
#include <utility>

namespace coop::commands::settings {
namespace {

using config::SetResult;

std::string NotChangedHere(const char* key) {
    return std::string(key) + " holds a credential; it is not set by a command.";
}

bool IsHostOnlySetting(const char* key) {
    if (!key) return false;
    const std::string_view k(key);
    return k == "net.allow_player_cheats" || k == "net.allow_other_builds";
}

// The row the first argument names, or null with the reply already made.
const config_registry::Row* NamedRow(const Ports& p, Context& ctx) {
    const std::string& word = ctx.texts[0];
    if (const char* credential = p.credentialKey(word)) {
        ctx.Reply(NotChangedHere(credential));
        return nullptr;
    }
    const config_registry::Row* row = p.findServerRow(word);
    if (row == nullptr) ctx.Reply("No server setting is named " + word + ".");
    return row;
}

// Records a setting the verb changed: the row's key and label as the target, the command line as
// the description. Called only when the row's text differs before and after.
void Record(const Ports& p, const Context& ctx, const config_registry::Row* row, const std::string& description) {
    if (!p.log) return;
    coop::permissions::Action a;
    FillSource(ctx, a);
    a.targetType = "setting";
    a.targetId = row->key;
    const char* label = config_registry::RowLabel(row);
    a.targetName = label ? label : row->key;
    a.description = description;
    p.log(a);
}

Handler SetHandler(const Ports& p) {
    return [p](Context& ctx) {
        const config_registry::Row* row = NamedRow(p, ctx);
        if (row == nullptr) return;
        if (!ctx.caller.isOperator && IsHostOnlySetting(row->key)) {
            ctx.Reply(std::string(row->key) + " can only be changed by the host.");
            return;
        }
        const std::string& value = ctx.texts[1];
        std::string why;
        if (!p.valid(row, value, &why)) { ctx.Reply(std::string(row->key) + ": " + why); return; }
        const std::string before = p.current(row);
        switch (p.set(row, value.c_str())) {
            case SetResult::Saved: {
                const std::string after = p.current(row);
                ctx.Reply(std::string(row->key) + " is now " + after + ".");
                if (after != before) Record(p, ctx, row, "/set " + std::string(row->key) + " " + after);
                break;
            }
            case SetResult::HeldNotSaved: {
                const std::string after = p.current(row);
                ctx.Reply(std::string(row->key) + " is now " + after +
                          " for this game; the settings file could not be written.");
                if (after != before) Record(p, ctx, row, "/set " + std::string(row->key) + " " + after);
                break;
            }
            case SetResult::Refused: ctx.Reply(std::string(row->key) + " was not changed."); break;
        }
    };
}

Handler ResetHandler(const Ports& p) {
    return [p](Context& ctx) {
        const config_registry::Row* row = NamedRow(p, ctx);
        if (row == nullptr) return;
        if (!ctx.caller.isOperator && IsHostOnlySetting(row->key)) {
            ctx.Reply(std::string(row->key) + " can only be changed by the host.");
            return;
        }
        const std::string before = p.current(row);
        switch (p.reset(row)) {
            case SetResult::Saved: {
                const std::string after = p.current(row);
                ctx.Reply(std::string(row->key) + " is back to " + after + ".");
                if (after != before) Record(p, ctx, row, "/reset " + std::string(row->key));
                break;
            }
            case SetResult::HeldNotSaved: {
                ctx.Reply(std::string(row->key) +
                          " could not be reset: the settings file could not be written, so its "
                          "stored value still answers.");
                if (p.current(row) != before) Record(p, ctx, row, "/reset " + std::string(row->key));
                break;
            }
            case SetResult::Refused: ctx.Reply(std::string(row->key) + " was not changed."); break;
        }
    };
}

CommandSpec SetSpec(const Ports& p) {
    CommandSpec c;
    c.name = "set";
    c.description = "Changes a server setting.";
    c.args = {{"setting", ArgKind::Word, false}, {"value", ArgKind::Rest, false}};
    c.handler = SetHandler(p);
    return c;
}

// /reset shares /set's node, so a grant of `multivoid.set` covers both verbs.
CommandSpec ResetSpec(const Ports& p) {
    CommandSpec c;
    c.name = "reset";
    c.description = "Puts a server setting back to its default.";
    c.nodeOf = "multivoid.set";
    c.args = {{"setting", ArgKind::Word, false}};
    c.handler = ResetHandler(p);
    return c;
}

}  // namespace

bool Register(Registry& reg, const Ports& p) {
    return reg.Register(SetSpec(p), nullptr) && reg.Register(ResetSpec(p), nullptr);
}

}  // namespace coop::commands::settings
