/*
 * ir/print.c - Deterministic textual dump for xo IR (`xo ir`).
 */

#include "ir/ir.h"

#include <float.h>
#include <inttypes.h>

/* Prints an operator token spelling for IR dumps. */
static const char *op_symbol(token_kind_t op) {
    switch (op) {
    case TOK_PLUS: return "+";
    case TOK_MINUS: return "-";
    case TOK_STAR: return "*";
    case TOK_SLASH: return "/";
    case TOK_PERCENT: return "%";
    case TOK_AMP: return "&";
    case TOK_PIPE: return "|";
    case TOK_CARET: return "^";
    case TOK_LT_LT: return "<<";
    case TOK_GT_GT: return ">>";
    case TOK_LT: return "<";
    case TOK_LT_EQ: return "<=";
    case TOK_GT: return ">";
    case TOK_GT_EQ: return ">=";
    case TOK_EQ_EQ: return "==";
    case TOK_BANG_EQ: return "!=";
    case TOK_EQ_EQ_EQ: return "===";
    case TOK_BANG_EQ_EQ: return "!==";
    case TOK_BANG: return "!";
    case TOK_TILDE: return "~";
    default: return token_kind_name(op);
    }
}

/* Prints a byte slice inside quotes with unambiguous escapes (including NUL). */
static void print_ir_str(FILE *out, const char *ptr, uint64_t len) {
    fputc('"', out);
    if (ptr != nullptr) {
        for (uint64_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)ptr[i];
            if (c == '\\' || c == '"') {
                fputc('\\', out);
                fputc((int)c, out);
            } else if (c == '\n') {
                fputs("\\n", out);
            } else if (c == '\r') {
                fputs("\\r", out);
            } else if (c == '\t') {
                fputs("\\t", out);
            } else if (c < 0x20 || c > 0x7e) {
                fprintf(out, "\\x%02x", c);
            } else {
                fputc((int)c, out);
            }
        }
    }
    fputc('"', out);
}

static void print_signed_int(FILE *out, type_id_t ty, uint64_t bits) {
    switch (ty) {
    case TYPE_I8: fprintf(out, "%" PRId8, (int8_t)bits); break;
    case TYPE_I16: fprintf(out, "%" PRId16, (int16_t)bits); break;
    case TYPE_I32: fprintf(out, "%" PRId32, (int32_t)bits); break;
    case TYPE_I64: fprintf(out, "%" PRId64, (int64_t)bits); break;
    case TYPE_UI8: fprintf(out, "%" PRIu8, (uint8_t)bits); break;
    case TYPE_UI16: fprintf(out, "%" PRIu16, (uint16_t)bits); break;
    case TYPE_UI32: fprintf(out, "%" PRIu32, (uint32_t)bits); break;
    case TYPE_UI64: fprintf(out, "%" PRIu64, bits); break;
    default: fprintf(out, "%" PRIu64, bits); break;
    }
}

bool ir_print(const ir_module_t *mod, FILE *out) {
    if (mod == nullptr || out == nullptr || !mod->ok) {
        return false;
    }
    char a[128];
    char b[128];

    for (size_t s = 0; s < mod->strings.len; s++) {
        fprintf(out, "str %zu ", s);
        print_ir_str(out, mod->strings.items[s].ptr, mod->strings.items[s].len);
        fputc('\n', out);
    }

    for (size_t fi = 0; fi < mod->fns.len; fi++) {
        const ir_fn_t *fn = &mod->fns.items[fi];
        fprintf(out, "fn %" PRIu32 " ", fn->id);
        if (fn->id == 0) {
            fputs("<main>", out);
        } else if (fn->name.len > 0) {
            fprintf(out, "%.*s", STR_ARG(fn->name));
        } else if (fn->is_task) {
            fprintf(out, "<task#%" PRIu32 ">", fn->id);
        } else {
            fprintf(out, "<fn#%" PRIu32 ">", fn->id);
        }
        fputc('(', out);
        for (uint32_t p = 0; p < fn->nparams; p++) {
            type_id_t pt = fn->slots.items[fn->params[p]].type;
            fprintf(out, "%s%s", p > 0 ? ", " : "", type_name(mod->types, pt, a, sizeof a));
        }
        fprintf(out, ") -> %s\n", type_name(mod->types, fn->return_type, a, sizeof a));

        for (uint32_t c = 0; c < fn->ncaptures; c++) {
            fprintf(out, "  cap %" PRIu32 " slot %" PRIu32 " %s\n", c, fn->captures[c],
                    type_name(mod->types, fn->slots.items[fn->captures[c]].type, a, sizeof a));
        }

        for (size_t s = 0; s < fn->slots.len; s++) {
            const ir_slot_t *sl = &fn->slots.items[s];
            if (sl->type == TYPE_NONE) {
                continue;
            }
            fprintf(out, "  slot %zu scope %" PRIu32 " %s %s", s, sl->scope_id,
                    type_name(mod->types, sl->type, a, sizeof a),
                    sl->is_receiver ? "recv" : bind_kind_name(sl->kind));
            if (sl->name.len > 0) {
                fprintf(out, " %.*s", STR_ARG(sl->name));
            }
            if (sl->alloc_kind == IR_ALLOC_REGION) {
                fprintf(out, " region %" PRIu32, sl->alloc_scope);
            } else if (sl->alloc_kind == IR_ALLOC_RC) {
                fputs(" rc", out);
            }
            fputc('\n', out);
        }

        for (size_t bi = 0; bi < fn->blocks.len; bi++) {
            const ir_block_t *blk = &fn->blocks.items[bi];
            if (blk->label != nullptr && blk->label[0] != '\0') {
                fprintf(out, "  block %zu (%s):\n", bi, blk->label);
            } else {
                fprintf(out, "  block %zu:\n", bi);
            }
            for (uint32_t ii = 0; ii < blk->inst_count; ii++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + ii];
                fputs("    ", out);
                switch (in->op) {
                case IR_CONST_INT:
                    fprintf(out, "%%%" PRIu32 " = const.int %s ", in->result,
                            type_name(mod->types, in->type, a, sizeof a));
                    print_signed_int(out, in->type, in->ival);
                    break;
                case IR_CONST_FLOAT:
                    fprintf(out, "%%%" PRIu32 " = const.float %s %.*g", in->result,
                            type_name(mod->types, in->type, a, sizeof a),
                            in->type == TYPE_F32 ? FLT_DECIMAL_DIG : DBL_DECIMAL_DIG, in->fval);
                    break;
                case IR_CONST_BOOL:
                    fprintf(out, "%%%" PRIu32 " = const.bool %s", in->result, in->bval ? "|" : "_");
                    break;
                case IR_CONST_STR:
                    fprintf(out, "%%%" PRIu32 " = const.str %" PRIu32, in->result, in->str_id);
                    break;
                case IR_CONST_UNIT:
                    fprintf(out, "%%%" PRIu32 " = const.unit", in->result);
                    break;
                case IR_MAP_NEW:
                    fprintf(out, "%%%" PRIu32 " = map.new %s", in->result,
                            type_name(mod->types, in->type, a, sizeof a));
                    if (in->map_new.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->map_new.scope_id);
                    } else if (in->map_new.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_MAP_PUT:
                    fprintf(out, "%%%" PRIu32 " = map.put %%%" PRIu32 ", %%%" PRIu32 ", %%%" PRIu32,
                            in->result, in->map_op.map, in->map_op.key, in->map_op.val);
                    break;
                case IR_MAP_GET:
                    fprintf(out, "%%%" PRIu32 " = map.get %%%" PRIu32 ", %%%" PRIu32,
                            in->result, in->map_op.map, in->map_op.key);
                    break;
                case IR_MAP_REMOVE:
                    fprintf(out, "%%%" PRIu32 " = map.remove %%%" PRIu32 ", %%%" PRIu32,
                            in->result, in->map_op.map, in->map_op.key);
                    break;
                case IR_MAP_HAS:
                    fprintf(out, "%%%" PRIu32 " = map.has %%%" PRIu32 ", %%%" PRIu32,
                            in->result, in->map_op.map, in->map_op.key);
                    break;
                case IR_MAP_LEN:
                    fprintf(out, "%%%" PRIu32 " = map.len %%%" PRIu32,
                            in->result, in->map_op.map);
                    break;
                case IR_MAP_SEED:
                    fprintf(out, "%%%" PRIu32 " = map.seed %%%" PRIu32 ", %%%" PRIu32 ", %%%" PRIu32,
                            in->result, in->map_op.map, in->map_op.key, in->map_op.val);
                    break;
                case IR_MAP_HASH_KEY:
                    fprintf(out, "%%%" PRIu32 " = map.hash_key %%%" PRIu32 ", %%%" PRIu32,
                            in->result, in->map_op.map, in->map_op.key);
                    break;
                case IR_MAP_BUCKET_INDEX:
                    fprintf(out, "%%%" PRIu32 " = map.bucket_index %%%" PRIu32 ", %%%" PRIu32,
                            in->result, in->map_op.map, in->map_op.key);
                    break;
                case IR_MAP_KEYS:
                    fprintf(out, "%%%" PRIu32 " = map.keys %%%" PRIu32,
                            in->result, in->map_op.map);
                    break;
                case IR_MAP_VALUES:
                    fprintf(out, "%%%" PRIu32 " = map.values %%%" PRIu32,
                            in->result, in->map_op.map);
                    break;
                case IR_MAP_ENTRIES:
                    fprintf(out, "%%%" PRIu32 " = map.entries %%%" PRIu32,
                            in->result, in->map_op.map);
                    break;
                case IR_CONST_FN:
                    if (in->fn_ref.target != INSTANCE_NONE) {
                        fprintf(out, "%%%" PRIu32 " = const.fn fn %" PRIu32 " %s", in->result,
                                in->fn_ref.target, type_name(mod->types, in->type, a, sizeof a));
                    } else {
                        fprintf(out, "%%%" PRIu32 " = const.fn %s", in->result,
                                type_name(mod->types, in->type, a, sizeof a));
                    }
                    break;
                case IR_CLOSURE_NEW:
                    fprintf(out, "%%%" PRIu32 " = closure.new fn %" PRIu32 "(", in->result,
                            in->closure_new.target);
                    for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : "",
                                fn->args.items[in->closure_new.arg_start + k]);
                    }
                    fputc(')', out);
                    if (in->closure_new.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->closure_new.scope_id);
                    } else if (in->closure_new.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_CALL_INDIRECT:
                    fprintf(out, "%%%" PRIu32 " = call.indirect %%%" PRIu32 "(", in->result,
                            in->call_indirect.callee);
                    for (uint32_t k = 0; k < in->call_indirect.arg_count; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : "",
                                fn->args.items[in->call_indirect.arg_start + k]);
                    }
                    fputc(')', out);
                    break;
                case IR_SPAWN:
                    fprintf(out, "%%%" PRIu32 " = spawn fn %" PRIu32 "(", in->result,
                            in->spawn.target);
                    for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : "",
                                fn->args.items[in->spawn.arg_start + k]);
                    }
                    fprintf(out, ") %s", type_name(mod->types, in->type, a, sizeof a));
                    break;
                case IR_JOIN:
                    if (in->result != IR_VAL_NONE) {
                        fprintf(out, "%%%" PRIu32 " = join %s %%%" PRIu32, in->result,
                                type_name(mod->types, in->type, a, sizeof a), in->unop.operand);
                    } else {
                        fprintf(out, "join %%%" PRIu32, in->unop.operand);
                    }
                    break;
                case IR_JOIN_FRAME_ENTER:
                    fprintf(out, "join.frame.enter %" PRIu32, in->scope_id);
                    break;
                case IR_JOIN_FRAME_EXIT:
                    if (in->result != IR_VAL_NONE) {
                        fprintf(out, "%%%" PRIu32 " = join.frame.exit %" PRIu32 " %s", in->result,
                                in->scope_id, type_name(mod->types, in->type, a, sizeof a));
                    } else {
                        fprintf(out, "join.frame.exit %" PRIu32 "%s", in->scope_id,
                                (in->flags & IR_F_JOIN_DISCARD) != 0 ? " discard" : "");
                    }
                    break;
                case IR_ALLOC:
                    fprintf(out, "%%%" PRIu32 " = alloc %s", in->result,
                            type_name(mod->types, in->type, a, sizeof a));
                    if (in->alloc.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->alloc.scope_id);
                    } else if (in->alloc.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_LIST_NEW:
                    fprintf(out, "%%%" PRIu32 " = list.new %s(", in->result,
                            type_name(mod->types, in->type, a, sizeof a));
                    for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : "",
                                fn->args.items[in->list_new.arg_start + k]);
                    }
                    fputc(')', out);
                    if (in->list_new.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->list_new.scope_id);
                    } else if (in->list_new.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_LIST_LEN:
                    fprintf(out, "%%%" PRIu32 " = list.len %%%" PRIu32, in->result,
                            in->unop.operand);
                    break;
                case IR_LIST_GET:
                    fprintf(out, "%%%" PRIu32 " = list.get %s %%%" PRIu32 ", %%%" PRIu32 "%s",
                            in->result, type_name(mod->types, in->type, a, sizeof a),
                            in->binop.lhs, in->binop.rhs,
                            (in->flags & IR_F_UNCHECKED) != 0 ? " unchecked" : "");
                    break;
                case IR_LIST_SET:
                    fprintf(out, "list.set %s %%%" PRIu32 ", %%%" PRIu32 ", %%%" PRIu32 "%s",
                            type_name(mod->types, in->aux_type, a, sizeof a),
                            in->list_set.list, in->list_set.index, in->list_set.val,
                            (in->flags & IR_F_UNCHECKED) != 0 ? " unchecked" : "");
                    break;
                case IR_LIST_PUSH:
                    fprintf(out, "list.push %s %%%" PRIu32 ", %%%" PRIu32,
                            type_name(mod->types, in->aux_type, a, sizeof a),
                            in->binop.lhs, in->binop.rhs);
                    break;
                case IR_LIST_RESERVE:
                    fprintf(out, "list.reserve %s %%%" PRIu32 ", %%%" PRIu32,
                            type_name(mod->types, in->aux_type, a, sizeof a),
                            in->binop.lhs, in->binop.rhs);
                    break;
                case IR_STR_BUILD:
                    fprintf(out, "%%%" PRIu32 " = str.build(", in->result);
                    for (uint32_t k = 0; k < in->str_build.part_count; k++) {
                        ir_str_part_t p = fn->str_parts.items[in->str_build.part_start + k];
                        if (k > 0) {
                            fputs(", ", out);
                        }
                        if (!p.is_hole) {
                            fprintf(out, "str %" PRIu32, p.str_id);
                        } else {
                            fprintf(out, "%s %%%" PRIu32,
                                    type_name(mod->types, p.type, a, sizeof a), p.val);
                        }
                    }
                    fputc(')', out);
                    if (in->str_build.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->str_build.scope_id);
                    } else if (in->str_build.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_STR_LEN:
                    fprintf(out, "%%%" PRIu32 " = str.len %%%" PRIu32, in->result,
                            in->unop.operand);
                    break;
                case IR_STR_GET:
                    fprintf(out, "%%%" PRIu32 " = str.get%s %%%" PRIu32 "[%%%" PRIu32 "]",
                            in->result, (in->flags & IR_F_UNCHECKED) != 0 ? ".unchecked" : "",
                            in->binop.lhs, in->binop.rhs);
                    break;
                case IR_STR_SLICE:
                    fprintf(out, "%%%" PRIu32 " = str.slice %%%" PRIu32 "[%%%" PRIu32 "..%%%" PRIu32 "]",
                            in->result, in->str_slice.str, in->str_slice.start, in->str_slice.end);
                    break;
                case IR_STR_CASE:
                    fprintf(out, "%%%" PRIu32 " = str.%s %%%" PRIu32, in->result,
                            in->str_alloc.subop != 0 ? "to_upper" : "to_lower", in->str_alloc.a);
                    if (in->str_alloc.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->str_alloc.scope_id);
                    } else if (in->str_alloc.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_STR_REPEAT:
                    fprintf(out, "%%%" PRIu32 " = str.repeat %%%" PRIu32 ", %%%" PRIu32, in->result,
                            in->str_alloc.a, in->str_alloc.b);
                    if (in->str_alloc.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->str_alloc.scope_id);
                    } else if (in->str_alloc.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_STR_JOIN:
                    fprintf(out, "%%%" PRIu32 " = str.join %%%" PRIu32 ", %%%" PRIu32, in->result,
                            in->str_alloc.a, in->str_alloc.b);
                    if (in->str_alloc.kind == IR_ALLOC_REGION) {
                        fprintf(out, " region %" PRIu32, in->str_alloc.scope_id);
                    } else if (in->str_alloc.kind == IR_ALLOC_RC) {
                        fputs(" rc", out);
                    }
                    break;
                case IR_STR_PARSE_INT:
                    fprintf(out, "%%%" PRIu32 " = str.parse_int %%%" PRIu32, in->result,
                            in->unop.operand);
                    break;
                case IR_STR_PARSE_FLOAT:
                    fprintf(out, "%%%" PRIu32 " = str.parse_float %%%" PRIu32, in->result,
                            in->unop.operand);
                    break;
                case IR_RETAIN:
                    fprintf(out, "retain %s %%%" PRIu32,
                            type_name(mod->types, in->aux_type, a, sizeof a), in->unop.operand);
                    break;
                case IR_RELEASE:
                    fprintf(out, "release %s %%%" PRIu32,
                            type_name(mod->types, in->aux_type, a, sizeof a), in->unop.operand);
                    break;
                case IR_RELEASE_SLOT:
                    fprintf(out, "%s %s slot %" PRIu32,
                            (in->flags & IR_F_MOVED) != 0 ? "clear.slot" : "release.slot",
                            type_name(mod->types, in->aux_type, a, sizeof a), in->slot_op.slot);
                    break;
                case IR_PTR_LOAD:
                    fprintf(out, "%%%" PRIu32 " = ptr.load %s %%%" PRIu32, in->result,
                            type_name(mod->types, in->type, a, sizeof a), in->unop.operand);
                    break;
                case IR_PTR_STORE:
                    fprintf(out, "ptr.store %s %%%" PRIu32 ", %%%" PRIu32,
                            type_name(mod->types, in->aux_type, a, sizeof a),
                            in->binop.lhs, in->binop.rhs);
                    break;
                case IR_LOAD_SLOT:
                    fprintf(out, "%%%" PRIu32 " = load %s slot %" PRIu32, in->result,
                            type_name(mod->types, in->type, a, sizeof a), in->slot_op.slot);
                    break;
                case IR_STORE_SLOT:
                    fprintf(out, "store slot %" PRIu32 ", %%%" PRIu32,
                            in->slot_op.slot, in->slot_op.val);
                    break;
                case IR_TUPLE_INIT: {
                    fprintf(out, "%%%" PRIu32 " = tuple.init(", in->result);
                    for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : "",
                                fn->args.items[in->struct_init.arg_start + k]);
                    }
                    fputc(')', out);
                    break;
                }
                case IR_TUPLE_GET:
                    fprintf(out, "%%%" PRIu32 " = tuple.get %%%" PRIu32 ".%" PRIu32,
                            in->result, in->field_get.base, in->field_get.field_index);
                    break;
                case IR_STRUCT_INIT: {
                    const shape_info_t *shape = &mod->shapes->items[in->struct_init.shape];
                    fprintf(out, "%%%" PRIu32 " = struct.init %.*s(", in->result,
                            STR_ARG(shape->name));
                    for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : "",
                                fn->args.items[in->struct_init.arg_start + k]);
                    }
                    fputc(')', out);
                    break;
                }
                case IR_FIELD_GET: {
                    const shape_info_t *shape = &mod->shapes->items[in->field_get.shape];
                    str_t fname = {0};
                    for (size_t m = 0; m < shape->members.len; m++) {
                        if (shape->members.items[m].kind == MEMBER_FIELD &&
                            shape->members.items[m].field_index == in->field_get.field_index) {
                            fname = shape->members.items[m].name;
                            break;
                        }
                    }
                    fprintf(out, "%%%" PRIu32 " = field.get %.*s.%.*s %%%" PRIu32, in->result,
                            STR_ARG(shape->name), STR_ARG(fname), in->field_get.base);
                    break;
                }
                case IR_FIELD_SET: {
                    fprintf(out, "field.set slot %" PRIu32, in->field_set.slot);
                    type_id_t cur_ty = fn->slots.items[in->field_set.slot].type;
                    for (uint32_t p = 0; p < in->field_set.path_len; p++) {
                        shape_id_t sid = type_shape_id(mod->types, cur_ty);
                        uint32_t fidx = fn->field_paths.items[in->field_set.path_start + p];
                        const shape_info_t *shape = &mod->shapes->items[sid];
                        str_t fname = {0};
                        for (size_t m = 0; m < shape->members.len; m++) {
                            if (shape->members.items[m].kind == MEMBER_FIELD &&
                                shape->members.items[m].field_index == fidx) {
                                fname = shape->members.items[m].name;
                                break;
                            }
                        }
                        fprintf(out, ".%.*s", STR_ARG(fname));
                        cur_ty = ir_field_type(mod, sid, fidx);
                    }
                    fprintf(out, ", %%%" PRIu32, in->field_set.val);
                    break;
                }
                case IR_BINOP:
                    fprintf(out, "%%%" PRIu32 " = binop %s %s %%%" PRIu32 ", %%%" PRIu32,
                            in->result, op_symbol(in->tok_op),
                            type_name(mod->types, in->aux_type, a, sizeof a),
                            in->binop.lhs, in->binop.rhs);
                    break;
                case IR_UNOP:
                    fprintf(out, "%%%" PRIu32 " = unop %s %s %%%" PRIu32, in->result,
                            op_symbol(in->tok_op),
                            type_name(mod->types, in->type, a, sizeof a), in->unop.operand);
                    break;
                case IR_CAST:
                    fprintf(out, "%%%" PRIu32 " = cast %s -> %s %%%" PRIu32, in->result,
                            type_name(mod->types, in->aux_type, a, sizeof a),
                            type_name(mod->types, in->type, b, sizeof b), in->unop.operand);
                    break;
                case IR_CALL:
                    fprintf(out, "%%%" PRIu32 " = call fn %" PRIu32 "(", in->result,
                            in->call.target);
                    for (uint32_t k = 0; k < in->call.arg_count; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : "",
                                fn->args.items[in->call.arg_start + k]);
                    }
                    fputc(')', out);
                    break;
                case IR_UNION_WRAP:
                    if (in->union_op.variant_idx == UINT32_MAX) {
                        fprintf(out, "%%%" PRIu32 " = union.wrap %s widen %%%" PRIu32,
                                in->result, type_name(mod->types, in->type, a, sizeof a),
                                in->union_op.operand);
                    } else {
                        fprintf(out, "%%%" PRIu32 " = union.wrap %s #%" PRIu32 " %%%" PRIu32,
                                in->result, type_name(mod->types, in->type, a, sizeof a),
                                in->union_op.variant_idx, in->union_op.operand);
                    }
                    break;
                case IR_UNION_TAG:
                    fprintf(out, "%%%" PRIu32 " = union.tag %s %%%" PRIu32, in->result,
                            type_name(mod->types, in->aux_type, a, sizeof a), in->unop.operand);
                    break;
                case IR_UNION_UNWRAP:
                    fprintf(out, "%%%" PRIu32 " = union.unwrap %s #%" PRIu32 " %%%" PRIu32,
                            in->result, type_name(mod->types, in->type, a, sizeof a),
                            in->union_op.variant_idx, in->union_op.operand);
                    break;
                case IR_PRINT:
                    fprintf(out, "%s %s %%%" PRIu32,
                            (in->flags & IR_F_STDERR) != 0 ? "eprint" : "print",
                            type_name(mod->types, in->aux_type, a, sizeof a), in->unop.operand);
                    break;
                case IR_SLEEP_MS:
                    fprintf(out, "sleep_ms %%%" PRIu32, in->unop.operand);
                    break;
                case IR_NOW_MS:
                    fprintf(out, "%%%" PRIu32 " = now_ms", in->result);
                    break;
                case IR_RTCALL:
                    if (in->result != IR_VAL_NONE) {
                        fprintf(out, "%%%" PRIu32 " = ", in->result);
                    }
                    fprintf(out, "rtcall %s", rtcall_get(in->rtcall.id)->name);
                    for (uint32_t k = 0; k < in->rtcall.nargs; k++) {
                        fprintf(out, "%s%%%" PRIu32, k > 0 ? ", " : " ", in->rtcall.args[k]);
                    }
                    break;
                case IR_CHECK:
                    fprintf(out, "check %%%" PRIu32 ", str %" PRIu32, in->check.operand,
                            mod->clauses.items[in->check.clause].msg);
                    break;
                case IR_SCOPE_ENTER:
                    fprintf(out, "scope.enter %" PRIu32, in->scope_id);
                    break;
                case IR_SCOPE_EXIT:
                    fprintf(out, "scope.exit %" PRIu32, in->scope_id);
                    break;
                case IR_REGION_ENTER:
                    fprintf(out, "region.enter %" PRIu32, in->scope_id);
                    break;
                case IR_REGION_EXIT:
                    fprintf(out, "region.exit %" PRIu32, in->scope_id);
                    break;
                }
                fputc('\n', out);
            }
            fputs("    ", out);
            switch (blk->term.kind) {
            case IR_TERM_BR:
                fprintf(out, "br block %" PRIu32 "\n", blk->term.target);
                break;
            case IR_TERM_COND_BR:
                fprintf(out, "cond_br %%%" PRIu32 ", block %" PRIu32 ", block %" PRIu32 "\n",
                        blk->term.cond, blk->term.target, blk->term.else_bb);
                break;
            case IR_TERM_RET:
                if (blk->term.err_exit) {
                    fputs("ret err_exit\n", out);
                } else if (blk->term.ret_val == IR_VAL_NONE) {
                    fputs("ret\n", out);
                } else {
                    fprintf(out, "ret %%%" PRIu32 "\n", blk->term.ret_val);
                }
                break;
            case IR_TERM_UNREACHABLE:
                fputs("unreachable\n", out);
                break;
            default:
                fputs("<no-term>\n", out);
                break;
            }
        }
    }
    return !ferror(out);
}
