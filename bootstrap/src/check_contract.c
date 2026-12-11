/* The type checker: the expression of `assert` and pure and hermetic code
 * (spec chapter 14). See check_internal.h.
 *
 * The expression of an `assert` (14.2) is checked like any other
 * expression, with Checker.contract set to CC_ASSERT. The expression
 * checkers consult it for the rules of 14.2: calls only to pure functions
 * (purity_call), no `mut` arguments, nothing that leaves the `assert`. */
#include "check_internal.h"

/* ---- The expression of `assert` --------------------------------------------------- */

void enter_contract(Checker *k, uint8_t cc, ContractSave *save)
{
    save->contract = k->contract;
    save->loops = k->contract_loops;
    k->contract = cc;
    k->contract_loops = k->loops.len;
}

void leave_contract(Checker *k, const ContractSave *save)
{
    k->contract = save->contract;
    k->contract_loops = save->loops;
}

void check_contract_expr(Checker *k, NodeId e)
{
    TypeId t = find_type(k, check_expr(k, e, TY_BOOL));
    if (t == TY_ERROR || t == TY_NEVER)
        return;
    if (!unify(k, t, TY_BOOL))
        kerr(k, e, "contract-not-bool", "a contract expression must be `bool`, found `%s`", tname(k, t));
}

void purity_call(Checker *k, NodeId at, uint32_t flags)
{
    Purity p = nf_purity(flags);
    if (p == PUR_PURE)
        return;
    if (p == PUR_NONE)
        k->impure_seen = true;
    if (k->contract)
        kerr(k, at, "impure-call", "an `assert` may call only `pure` functions%s",
             p == PUR_HERMETIC ? ", not `hermetic` ones" : "");
    else if (k->pure && p == PUR_NONE)
        kerr(k, at, "impure-call", "pure and hermetic code may call only `pure` and `hermetic` functions");
}

