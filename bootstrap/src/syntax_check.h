#ifndef BHOPC_SYNTAX_CHECK_H
#define BHOPC_SYNTAX_CHECK_H

#include "ast.h"

/* Reports the forms that the grammar accepts but the language rejects
 * (Appendix A.7), each with its own slug. These checks need only the tree
 * of one file. */
void check_syntax(Compiler *c, const Ast *ast);

#endif
