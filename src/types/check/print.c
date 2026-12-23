/*
 * types/check/print.c - Deterministic textual dump for `xo check`.
 */

#include "types/check.h"

#include <inttypes.h>

/* Prints ` sym <id> <name>` and, when `slot`, ` slot <scope>:<index>`. */
static void print_symbol(FILE *out, const check_t *check, symbol_id_t symbol, bool slot) {
    const symbol_t *sym = &check->names.symbols.items[symbol];
    fprintf(out, " sym %" PRIu32 " %.*s", symbol, STR_ARG(sym->name));
    if (slot) {
        fprintf(out, " slot %" PRIu32 ":%" PRIu32, sym->slot.scope, sym->slot.index);
    }
}

/* Prints the header line of `inst`. */
static void print_header(FILE *out, const check_t *check, const fn_instance_t *inst) {
    const fn_info_t *info = &check->names.fns.items[inst->fn_info];
    char buf[128];
    fprintf(out, "instance %" PRIu32 " ", inst->id);
    if (inst->key.fn.node == 0) {
        fputs("<main>", out);
    } else if (info->name.len > 0) {
        fprintf(out, "%.*s", STR_ARG(info->name));
    } else if (info->is_task) {
        fprintf(out, "<task#%" PRIu32 ">", info->node);
    } else {
        fprintf(out, "<fn#%" PRIu32 ">", info->node);
    }
    fputc('(', out);
    for (uint32_t i = 0; i < inst->key.nargs; i++) {
        fprintf(out, "%s%s", i > 0 ? ", " : "",
                type_name(&check->types, inst->key.args[i], buf, sizeof buf));
    }
    fprintf(out, ") -> %s\n", type_name(&check->types, inst->return_type, buf, sizeof buf));
}

bool check_print(const check_t *check, FILE *out) {
    if (check == nullptr || out == nullptr || check->oom) {
        return false;
    }
    char buf[128];
    for (size_t s = 0; s < check->names.shapes.len; s++) {
        const shape_info_t *shape = &check->names.shapes.items[s];
        if (shape->is_anon) {
            continue;
        }
        fprintf(out, "shape %.*s\n", STR_ARG(shape->name));
        for (size_t m = 0; m < shape->members.len; m++) {
            const shape_member_t *mem = &shape->members.items[m];
            if (mem->kind == MEMBER_FIELD) {
                type_id_t ft = check_field_type(check, (shape_id_t)s, mem->field_index);
                fprintf(out, "  %s field %.*s: %s%s\n", bind_kind_name(mem->bind_kind),
                        STR_ARG(mem->name), type_name(&check->types, ft, buf, sizeof buf),
                        mem->has_default ? " (default)" : "");
            } else {
                fprintf(out, "  %s method %.*s\n", bind_kind_name(mem->bind_kind),
                        STR_ARG(mem->name));
            }
        }
    }
    for (size_t i = 0; i < check->instances.len; i++) {
        const fn_instance_t *inst = check->instances.items[i];
        print_header(out, check, inst);
        for (uint32_t j = 0; j < inst->count; j++) {
            if (inst->types[j] == TYPE_NONE) {
                continue;
            }
            node_id_t id = inst->lo + j;
            const ast_node_t *node = ast_get(check->ast, id);
            fprintf(out, "  #%" PRIu32 " %s: %s", id, ast_kind_name(node->kind),
                    type_name(&check->types, inst->types[j], buf, sizeof buf));
            symbol_id_t symbol = check->names.symbol_of[id];
            if (node->kind == AST_CALL && inst->targets[j] != INSTANCE_NONE) {
                fprintf(out, " -> instance %" PRIu32, inst->targets[j]);
            } else if ((node->kind == AST_BIND_ITEM || node->kind == AST_EFFECT ||
                        node->kind == AST_SPAWN || node->kind == AST_JOIN) &&
                       symbol != SYMBOL_NONE) {
                const symbol_t *sym = &check->names.symbols.items[symbol];
                bool assign = node->kind == AST_BIND_ITEM &&
                              (check->names.flags[id] & RESOLVE_F_ASSIGN) != 0;
                fprintf(out, " %s", assign ? "assign" : bind_kind_name(sym->kind));
                print_symbol(out, check, symbol, true);
                if (node->kind == AST_SPAWN && inst->targets[j] != INSTANCE_NONE) {
                    fprintf(out, " -> instance %" PRIu32, inst->targets[j]);
                }
            } else if (node->kind == AST_SPAWN && inst->targets[j] != INSTANCE_NONE) {
                fprintf(out, " -> instance %" PRIu32, inst->targets[j]);
            } else if (node->kind == AST_IDENT && symbol != SYMBOL_NONE) {
                const symbol_t *sym = &check->names.symbols.items[symbol];
                bool param = sym->decl == id;
                if (param) {
                    fputs(" param", out);
                }
                print_symbol(out, check, symbol, param);
            }
            fputc('\n', out);
        }
    }
    return !ferror(out);
}
