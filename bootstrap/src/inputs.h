/* Compiler input selection runs before imports or declaration registration. */
#ifndef BHOPC_INPUTS_H
#define BHOPC_INPUTS_H
#include "ast.h"
void compiler_inputs(Compiler *c, Ast *ast);
#endif
