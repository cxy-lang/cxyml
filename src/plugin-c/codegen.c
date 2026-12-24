//
// Cxyml plugin - Code Generator
//
// Transforms a CxymlNode tree into a linked list of CXY AstNode statements
// that write HTML to an OutputStream.
//
// Generation strategy
// -------------------
// Built-in elements  (tag starts with lowercase):
//   Static fragments (tag names, attribute scaffolding, text, closing tags)
//   are accumulated in a fold buffer.  A single  os << "concatenated"  node
//   is emitted only when the run of static content is broken by something
//   dynamic — an interpolation, a component, a for loop, or an if block.
//
// Custom components  (tag starts with uppercase):
//   Flush the fold buffer, then instantiate and call .render(os):
//     {
//         var _cxymlN = MyComponent(props...)
//         _cxymlN.render(os)
//     }
//
// Text nodes:
//   appendStatic() — folded into the surrounding static run.
//
// Interpolation nodes:
//   Flush, then:  _xmlStream << expr      (writes escaped value to _xmlStream)
//
// For directive  {{ for var in expr }} … {{ /for }}:
//   Flush, then emit a ForStmt whose body is generated into a fresh list.
//
// If directive  {{ if cond }} … {{ else if cond }} … {{ else }} … {{ /if }}:
//   Flush, then emit an IfStmt chain built recursively via buildIfNode().
//
// Fold buffer
// -----------
// CodegenCtx.segments is a DynArray of  const char *  (interned strings).
// appendStatic()   — push one segment onto the array.
// flushStatic()    — join all segments into one interned string, emit
//                    os << "joined", clear the array.
// Any dynamic node calls flushStatic() before inserting its own AST node,
// so the invariant "buffer is empty after any dynamic emit" is maintained.
//

#include "state.h"

#include <cxy/core/array.h>
#include <cxy/core/log.h>
#include <cxy/core/mempool.h>
#include <cxy/core/strpool.h>
#include <cxy/ast.h>
#include <cxy/flag.h>
#include <cxy/operator.h>
#include <cxy/strings.h>
#include <cxy/plugin.h>

#include <assert.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Context passed through every codegen function
// ============================================================================

typedef struct CodegenCtx {
    CxyPluginContext *ctx;          // plugin context (pool, strings, log)
    AstNode          *osRef;        // resolved reference to the `os` parameter
    AstNode          *xmlStreamRef; // reference to the `_xmlStream` variable
    u32               varCounter;   // monotonically increasing suffix for _cxymlN

    // Static-string fold buffer.
    // Segments are interned const char * values accumulated between dynamic
    // nodes.  flushStatic() joins them into one os << write and clears.
    DynArray          segments;  // DynArray<const char *>
    FileLoc           segLoc;    // source location of the first buffered segment
} CodegenCtx;

// ============================================================================
// Fold buffer helpers
// ============================================================================

// Pushes one static fragment `str` (interned) onto the fold buffer; `loc`
// is kept when it is the first fragment, for the eventual os << node.
static void appendStatic(CodegenCtx    *cg,
                          const FileLoc *loc,
                          const char    *str)
{
    if (dynArrayEmpty(&cg->segments))
        cg->segLoc = *loc;
    pushStringOnDynArray(&cg->segments, str);
}

// Joins the buffered fragments into one interned string, appends a single
// `os << "..."` statement to `stmts`, and clears the buffer.  Does nothing
// when the buffer is empty.
static void flushStatic(CodegenCtx  *cg,
                         AstNodeList *stmts)
{
    if (dynArrayEmpty(&cg->segments))
        return;

    const char *str;

    if (cg->segments.size == 1) {
        // Single segment — use directly without extra allocation.
        str = dynArrayAt(const char **, &cg->segments, 0);
    }
    else {
        // Multiple segments — concatenate into a temporary heap buffer,
        // intern the result, then free the temp buffer.
        size_t total = 0;
        for (size_t i = 0; i < cg->segments.size; i++)
            total += strlen(dynArrayAt(const char **, &cg->segments, i));

        char *buf = malloc(total + 1);
        char *p   = buf;
        for (size_t i = 0; i < cg->segments.size; i++) {
            const char *seg = dynArrayAt(const char **, &cg->segments, i);
            size_t len = strlen(seg);
            memcpy(p, seg, len);
            p += len;
        }
        *p = '\0';

        str = makeStringSized(cg->ctx->strings, buf, (u32)total);
        free(buf);
    }

    // Emit  os << "str"
    AstNode *lit  = makeStringLiteral(cg->ctx->pool, &cg->segLoc, str, NULL, NULL);
    AstNode *write = makeExprStmt(
        cg->ctx->pool, &cg->segLoc, flgNone,
        makeBinaryExpr(cg->ctx->pool, &cg->segLoc, flgNone,
                       deepCloneAstNode(cg->ctx->pool, cg->osRef),
                       opShl, lit, NULL, NULL),
        NULL, NULL);
    insertAstNode(stmts, write);

    clearDynArray(&cg->segments);
}

// ============================================================================
// Internal helpers  (unchanged from original)
// ============================================================================

// Returns a fresh interned local name, _cxyml0, _cxyml1, ... for a
// component or inserted view.
static cstring nextVarName(CodegenCtx *cg)
{
    return makeStringf(cg->ctx->strings, "_cxyml%u", cg->varCounter++);
}

// Parses `len` bytes of Cxy expression `code` with the compiler's parser,
// located at `loc`.  Returns the expression node, or NULL after the
// compiler reported a syntax error.
static inline AstNode *parseExpr(CodegenCtx    *cg,
                                 const char    *code,
                                 size_t         len,
                                 const FileLoc *loc)
{
    return cxyParseExpressionWithStructs(cg->ctx, code, len, loc);
}

// Builds the statement `os << rhs` (unescaped), located at `loc`.
static AstNode *makeStreamWrite(CodegenCtx    *cg,
                                const FileLoc *loc,
                                AstNode       *rhs)
{
    return makeExprStmt(
        cg->ctx->pool, loc, flgNone,
        makeBinaryExpr(cg->ctx->pool, loc, flgNone,
                       deepCloneAstNode(cg->ctx->pool, cg->osRef),
                       opShl, rhs, NULL, NULL),
        NULL, NULL);
}

// Builds the statement `_xmlStream << expr` (HTML-escaped), located at `loc`.
static AstNode *makeEscapedWrite(CodegenCtx    *cg,
                                 const FileLoc *loc,
                                 AstNode       *expr)
{
    return makeExprStmt(
        cg->ctx->pool, loc, flgNone,
        makeBinaryExpr(cg->ctx->pool, loc, flgNone,
                       deepCloneAstNode(cg->ctx->pool, cg->xmlStreamRef),
                       opShl, expr, NULL, NULL),
        NULL, NULL);
}

// ============================================================================
// Forward declaration  (elements and if/for recurse into children)
// ============================================================================

// Generates any node into `stmts` by kind.  Returns false after an error.
static bool generateNode(CodegenCtx *cg, const CxymlNode *node, AstNodeList *stmts);

// ============================================================================
// Text node  —  pure static, just append to fold buffer
// ============================================================================

// Appends a text node's (already normalised) value to the static run.
// Always returns true.
static bool generateText(CodegenCtx      *cg,
                          const CxymlNode *node,
                          AstNodeList     *stmts)
{
    (void)stmts; // text never flushes on its own
    appendStatic(cg, &node->loc, node->text.value);
    return true;
}

// ============================================================================
// Interpolation node  —  dynamic boundary: flush then emit escaped write
// ============================================================================

// Writes {{ expr }} in content: flushes the static run, then appends
// `_xmlStream << expr` (HTML-escaped).  Returns false when the expression
// does not parse (the compiler reported it).
static bool generateInterp(CodegenCtx      *cg,
                            const CxymlNode *node,
                            AstNodeList     *stmts)
{
    AstNode *expr = parseExpr(cg,
                              node->interp.expr,
                              strlen(node->interp.expr),
                              &node->interp.exprLoc);
    if (expr == NULL)
        return false;

    flushStatic(cg, stmts);
    insertAstNode(stmts, makeEscapedWrite(cg, &node->loc, expr));
    return true;
}

// ============================================================================
// Attribute values
// ============================================================================

// Finds the end of the {{ ... }} whose content starts at `s` (just after the
// opening '{{').  Nested braces and Cxy string/char literals are skipped,
// as in the lexer.  Returns a pointer to the closing '}}', or NULL when
// there is none.
static const char *findInterpClose(const char *s)
{
    int depth = 0;
    for (const char *c = s; *c; c++) {
        if (*c == '"' || *c == '\'') {
            char quote = *c++;
            while (*c && *c != quote) {
                if (*c == '\\' && c[1])
                    c++;
                c++;
            }
            if (!*c)
                return NULL;
            continue;
        }
        if (*c == '{')
            depth++;
        else if (*c == '}') {
            if (depth > 0)
                depth--;
            else if (c[1] == '}')
                return c;
        }
    }
    return NULL;
}

// True when `name` is an event-handler attribute (on*, any case).  The
// browser decodes entities before it runs the handler, so HTML escaping
// does not protect a dynamic value there.
static bool isEventHandlerAttr(const char *name)
{
    return (name[0] == 'o' || name[0] == 'O') &&
           (name[1] == 'n' || name[1] == 'N');
}

// True when a quoted attribute value contains a {{ ... }} interpolation.
static bool valueHasInterp(const char *value)
{
    return value != NULL && strstr(value, "{{") != NULL;
}

// Returns `len` bytes of `src` interned, with every '"' written as
// '&quot;', so the text can sit inside a double-quoted attribute value.
static const char *quoteStaticValue(CodegenCtx *cg, const char *src, size_t len)
{
    size_t quotes = 0;
    for (size_t i = 0; i < len; i++)
        quotes += src[i] == '"';
    if (quotes == 0)
        return makeStringSized(cg->ctx->strings, src, (u32)len);

    char  *buf = malloc(len + quotes * 5 + 1);
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '"') {
            memcpy(buf + out, "&quot;", 6);
            out += 6;
        }
        else {
            buf[out++] = src[i];
        }
    }
    const char *str = makeStringSized(cg->ctx->strings, buf, (u32)out);
    free(buf);
    return str;
}

// Writes the body of a quoted attribute value (between the quotes).
// Static text is folded with '"' quoted; each {{ expr }} inside is written
// HTML-escaped through _xmlStream, like `name={{ expr }}`.  Control
// directives ({{ if }}, {{ for }} ...) are not allowed inside.
// Returns false after reporting an error.
static bool generateQuotedValue(CodegenCtx      *cg,
                                const CxymlAttr *attr,
                                AstNodeList     *stmts)
{
    const char *cur = attr->value;
    for (;;) {
        const char *open = strstr(cur, "{{");
        size_t      run  = open ? (size_t)(open - cur) : strlen(cur);
        if (run > 0)
            appendStatic(cg, &attr->valueLoc, quoteStaticValue(cg, cur, run));
        if (open == NULL)
            return true;

        const char *close = findInterpClose(open + 2);
        if (close == NULL) {
            logError(cg->ctx->L, &attr->valueLoc,
                     "cxyml: unterminated '{{{{ ... }}' in the value of '{s}'",
                     (FormatArg[]){{.s = attr->name}});
            return false;
        }

        const char *expr = open + 2;
        while (expr < close && isAsciiSpace(*expr))
            expr++;
        if (*expr == '/' || strncmp(expr, "if ", 3) == 0 ||
            strncmp(expr, "for ", 4) == 0 || strncmp(expr, "else", 4) == 0)
        {
            logError(cg->ctx->L, &attr->valueLoc,
                     "cxyml: control directives cannot be used inside the quoted "
                     "value of '{s}'; compute the value in an expression instead",
                     (FormatArg[]){{.s = attr->name}});
            return false;
        }

        const char *code = makeStringSized(cg->ctx->strings, open + 2,
                                           (u32)(close - (open + 2)));
        AstNode *node = parseExpr(cg, code, strlen(code), &attr->valueLoc);
        if (node == NULL)
            return false;

        flushStatic(cg, stmts);
        insertAstNode(stmts, makeEscapedWrite(cg, &attr->valueLoc, node));
        cur = close + 2;
    }
}

// ============================================================================
// Open-tag  —  appends static parts to fold buffer;
//              dynamic attribute values cause a localised flush
// ============================================================================

// Writes `<tag` and the attributes of a built-in element (not the closing
// '>' or '/>').
//   name="static"   folded, with '"' in the value written as &quot;
//   name="a {{x}}"  folded static parts, escaped writes for each {{ }}
//   name={{ x }}    escaped write of x through _xmlStream
//   name            folded flag
//   {{ x }}         cxymlRenderAttribute(os, _xmlStream, x) (see view.cxy)
// A dynamic value on an event handler (on*) is an error.
// Returns false after reporting an error.
static bool generateOpenTag(CodegenCtx      *cg,
                             const CxymlNode *node,
                             AstNodeList     *stmts)
{
    const char *openStr = makeStringf(cg->ctx->strings,
                                      "<%s", node->element.tag);
    appendStatic(cg, &node->loc, openStr);

    for (const CxymlAttr *attr = node->element.attrs;
         attr;
         attr = attr->next)
    {
        if (attr->name == NULL) {
            // Custom dynamic attribute: {{ expr }}
            // Flush static buffer accumulated so far (e.g. "<div class=\"btn\"")
            flushStatic(cg, stmts);

            AstNode *expr = parseExpr(cg,
                                      attr->interpExpr,
                                      strlen(attr->interpExpr),
                                      &attr->valueLoc);
            if (expr == NULL)
                return false;

            // Emit: cxymlRenderAttribute(os, _xmlStream, expr)
            AstNode *renderAttrFn = makeIdentifier(cg->ctx->pool, &attr->valueLoc,
                                                   makeString(cg->ctx->strings,
                                                              "cxymlRenderAttribute"),
                                                   0, NULL, NULL);
            AstNode *osArg        = deepCloneAstNode(cg->ctx->pool, cg->osRef);
            AstNode *xmlStreamArg = deepCloneAstNode(cg->ctx->pool, cg->xmlStreamRef);
            osArg->next           = xmlStreamArg;
            xmlStreamArg->next    = expr;
            AstNode *call = makeMacroCallAstNode(cg->ctx->pool, &attr->valueLoc, flgNone,
                                                 renderAttrFn, osArg, NULL);
            insertAstNode(stmts, makeExprStmt(cg->ctx->pool, &attr->valueLoc, flgNone, call, NULL, NULL));
            continue;
        }

        bool dynamic = attr->interpExpr != NULL || valueHasInterp(attr->value);
        if (dynamic && isEventHandlerAttr(attr->name)) {
            logError(cg->ctx->L, &attr->nameLoc,
                     "cxyml: '{s}' cannot take a dynamic value: the browser decodes "
                     "the escaping before it runs the handler; pass the data in a "
                     "data-* attribute instead",
                     (FormatArg[]){{.s = attr->name}});
            return false;
        }

        if (attr->interpExpr != NULL) {
            // Dynamic attribute value:
            //   fold " name=\"", flush, emit escaped expr, fold "\""
            const char *prefix = makeStringf(cg->ctx->strings,
                                             " %s=\"", attr->name);
            appendStatic(cg, &attr->nameLoc, prefix);
            flushStatic(cg, stmts);

            AstNode *expr = parseExpr(cg,
                                      attr->interpExpr,
                                      strlen(attr->interpExpr),
                                      &attr->valueLoc);
            if (expr == NULL)
                return false;

            insertAstNode(stmts, makeEscapedWrite(cg, &attr->valueLoc, expr));
            appendStatic(cg, &attr->valueLoc, "\"");
        }
        else if (attr->value != NULL) {
            // Quoted value:  fold  " name=\"value\""  (with any {{ }} inside
            // written as escaped expressions)
            appendStatic(cg, &attr->nameLoc,
                         makeStringf(cg->ctx->strings, " %s=\"", attr->name));
            if (!generateQuotedValue(cg, attr, stmts))
                return false;
            appendStatic(cg, &attr->valueLoc, "\"");
        }
        else {
            // Boolean flag attribute:  fold  " name"
            const char *flagStr = makeStringf(cg->ctx->strings,
                                              " %s", attr->name);
            appendStatic(cg, &attr->nameLoc, flagStr);
        }
    }

    return true;
}

// ============================================================================
// Action hook call:  this.action("actionId", "tag")
// ============================================================================

// Builds the statement `this.action("actionId", "tag")` for an
// `<@actionId:tag>` element, located at `loc`.
static AstNode *makeActionCall(CodegenCtx    *cg,
                               const FileLoc *loc,
                               const char    *actionId,
                               const char    *tag)
{
    MemPool *pool    = cg->ctx->pool;
    StrPool *strings = cg->ctx->strings;

    AstNode *thisPath       = makePath(pool, loc,
                                       makeString(strings, "this"),
                                       flgNone, NULL);
    AstNode *actionIdent    = makeIdentifier(pool, loc,
                                             makeString(strings, "action"),
                                             0, NULL, NULL);
    AstNode *memberExpr     = makeMemberExpr(pool, loc, flgNone,
                                             thisPath, actionIdent, NULL, NULL);

    AstNode *idArg          = makeStringLiteral(pool, loc,
                                                makeString(strings, actionId),
                                                NULL, NULL);
    AstNode *tagArg         = makeStringLiteral(pool, loc,
                                                makeString(strings, tag),
                                                NULL, NULL);
    idArg->next             = tagArg;

    AstNode *call           = makeCallExpr(pool, loc, memberExpr, idArg, flgNone, NULL, NULL);
    return makeExprStmt(pool, loc, flgNone, call, NULL, NULL);
}

// ============================================================================
// Built-in element  (lowercase tag)
// All static fragments fold into surrounding runs; children are recursed.
// ============================================================================

// Writes a built-in (lowercase) element: optional action call, open tag and
// attributes, then for a void tag " />", otherwise ">" + children +
// "</tag>" (also for `<div />`).  Returns false after reporting an error.
static bool generateBuiltin(CodegenCtx      *cg,
                             const CxymlNode *node,
                             AstNodeList     *stmts)
{
    if (node->element.actionId != NULL) {
        flushStatic(cg, stmts);
        insertAstNode(stmts, makeActionCall(cg, &node->loc,
                                            node->element.actionId,
                                            node->element.tag));
    }

    if (!generateOpenTag(cg, node, stmts))
        return false;

    if (cxymlIsVoidTag(node->element.tag)) {
        appendStatic(cg, &node->loc, " />");
        return true;
    }

    appendStatic(cg, &node->loc, ">");

    for (const CxymlNode *child = node->element.children;
         child;
         child = (const CxymlNode *)child->next)
    {
        if (!generateNode(cg, child, stmts))
            return false;
    }

    const char *closeStr = makeStringf(cg->ctx->strings,
                                       "</%s>", node->element.tag);
    appendStatic(cg, &node->loc, closeStr);
    return true;
}

// ============================================================================
// Custom component  (uppercase tag)  —  dynamic boundary
//
// Generates:
//   {
//       var _cxymlN = TagName(attr_expr_or_string, ...)
//       _cxymlN.render(os)
//   }
// ============================================================================

// Writes a component (uppercase) element as a block that constructs it with
// its attribute values as positional arguments, sets its parent to `this`
// and calls render(os).  Children, flag attributes, unnamed attributes and
// {{ }} in a quoted value are errors.  Returns false after reporting one.
static bool generateComponent(CodegenCtx      *cg,
                               const CxymlNode *node,
                               AstNodeList     *stmts)
{
    MemPool       *pool    = cg->ctx->pool;
    StrPool       *strings = cg->ctx->strings;
    const FileLoc *loc     = &node->loc;

    if (node->element.actionId != NULL) {
        flushStatic(cg, stmts);
        insertAstNode(stmts, makeActionCall(cg, loc,
                                            node->element.actionId,
                                            node->element.tag));
    }

    // Children are not passed to components: reject them rather than drop
    // them.
    if (node->element.children != NULL) {
        logError(cg->ctx->L, &node->element.children->loc,
                 "cxyml: <{s}> is a component and its children would not be "
                 "rendered; pass them as a prop and write them with "
                 "<@insert view={{{{ ... }} />",
                 (FormatArg[]){{.s = node->element.tag}});
        return false;
    }

    // 1. Build constructor argument list from attributes (in order)
    AstNodeList ctorArgs = {};

    for (const CxymlAttr *attr = node->element.attrs; attr; attr = attr->next) {
        AstNode *argExpr = NULL;

        if (attr->name == NULL) {
            logError(cg->ctx->L, &attr->valueLoc,
                     "cxyml: <{s}> is a component; an unnamed '{{{{ expr }}' "
                     "attribute cannot be passed to it",
                     (FormatArg[]){{.s = node->element.tag}});
            return false;
        }
        if (attr->interpExpr == NULL && attr->value == NULL) {
            logError(cg->ctx->L, &attr->nameLoc,
                     "cxyml: <{s}> is a component; flag attribute '{s}' has no "
                     "value to pass (write {s}={{{{ true }})",
                     (FormatArg[]){{.s = node->element.tag},
                                   {.s = attr->name},
                                   {.s = attr->name}});
            return false;
        }
        if (valueHasInterp(attr->value)) {
            logError(cg->ctx->L, &attr->valueLoc,
                     "cxyml: <{s}> is a component; '{{{{ }}' inside the quoted "
                     "value of '{s}' is not expanded for components (write "
                     "{s}={{{{ expr }})",
                     (FormatArg[]){{.s = node->element.tag},
                                   {.s = attr->name},
                                   {.s = attr->name}});
            return false;
        }

        if (attr->interpExpr != NULL) {
            argExpr = parseExpr(cg,
                                attr->interpExpr,
                                strlen(attr->interpExpr),
                                &attr->valueLoc);
            if (argExpr == NULL)
                return false;
        }
        else if (attr->value != NULL) {
            argExpr = makeStringLiteral(pool, &attr->valueLoc,
                                        attr->value, NULL, NULL);
        }
        if (argExpr != NULL)
            insertAstNode(&ctorArgs, argExpr);
    }

    // 2.  var _cxymlN = TagName(args...)
    cstring  varName  = nextVarName(cg);
    AstNode *typePath = makePath(pool, loc,
                                 makeString(strings, node->element.tag),
                                 flgNone, NULL);
    AstNode *ctorCall = makeCallExpr(pool, loc, typePath,
                                     ctorArgs.first, flgNone, NULL, NULL);
    AstNode *varDecl  = makeVarDecl(pool, loc, flgNone, varName,
                                    NULL, ctorCall, NULL, NULL);

    // 3.  _cxymlN.setParent(this)
    AstNode *varRef2         = makeIdentifier(pool, loc, varName, 0, NULL, NULL);
    AstNode *setParentIdent  = makeIdentifier(pool, loc,
                                              makeString(strings, "setParent"),
                                              0, NULL, NULL);
    AstNode *setParentMember = makeMemberExpr(pool, loc, flgNone,
                                              varRef2, setParentIdent, NULL, NULL);
    AstNode *thisArg         = makePath(pool, loc,
                                        makeString(strings, "this"),
                                        flgNone, NULL);
    AstNode *setParentCall   = makeCallExpr(pool, loc, setParentMember,
                                            thisArg, flgNone, NULL, NULL);
    AstNode *setParentStmt   = makeExprStmt(pool, loc, flgNone,
                                            setParentCall, NULL, NULL);

    // 4.  _cxymlN.render(os)
    AstNode *varRef      = makeIdentifier(pool, loc, varName, 0, NULL, NULL);
    AstNode *renderIdent = makeIdentifier(pool, loc,
                                          makeString(strings, "render"),
                                          0, NULL, NULL);
    AstNode *memberExpr  = makeMemberExpr(pool, loc, flgNone,
                                          varRef, renderIdent, NULL, NULL);
    AstNode *renderCall  = makeCallExpr(pool, loc, memberExpr,
                                        deepCloneAstNode(pool, cg->osRef),
                                        flgNone, NULL, NULL);
    AstNode *renderStmt  = makeExprStmt(pool, loc, flgNone,
                                        renderCall, NULL, NULL);

    varDecl->next       = setParentStmt;
    setParentStmt->next = renderStmt;

    // 5. Component is a dynamic boundary — flush static, then insert block
    flushStatic(cg, stmts);
    insertAstNode(stmts, makeBlockStmt(pool, loc, varDecl, NULL, NULL));
    return true;
}

// ============================================================================
// If directive  —  dynamic boundary
//
// buildIfNode() is recursive (handles else-if / else chains) and returns
// an AstNode* so it can be passed as the `otherwise` argument to makeIfStmt.
// generateIf() is the public wrapper: flushes static then inserts the node.
//
// Branch kinds:
//   condition != NULL  →  if / else-if  →  makeIfStmt(cond, then, otherwise)
//   condition == NULL  →  bare else     →  makeBlockStmt(body)
// ============================================================================

// Builds the IfStmt for one if / else-if branch, recursing into the rest of
// the chain; a bare else branch gives just its block.  Returns the node,
// or NULL after reporting an error.
static AstNode *buildIfNode(CodegenCtx *cg, const CxymlNode *node)
{
    MemPool       *pool = cg->ctx->pool;
    const FileLoc *loc  = &node->loc;

    // Generate the then-body into a fresh statement list.
    // The shared fold buffer is empty on entry (invariant maintained by
    // flushStatic calls at every dynamic boundary).
    AstNodeList bodyStmts = {};

    for (const CxymlNode *child = node->ifNode.thenBody;
         child;
         child = (const CxymlNode *)child->next)
    {
        if (!generateNode(cg, child, &bodyStmts))
            return NULL;
    }
    flushStatic(cg, &bodyStmts); // flush any trailing static inside the body

    AstNode *thenBlock = makeBlockStmt(pool, loc, bodyStmts.first, NULL, NULL);

    // Bare else branch: no condition — return the body block directly.
    // The parent makeIfStmt receives it as its `otherwise` argument.
    if (node->ifNode.condition == NULL)
        return thenBlock;

    // if / else-if branch: parse condition
    AstNode *condExpr = parseExpr(cg,
                                  node->ifNode.condition,
                                  strlen(node->ifNode.condition),
                                  &node->ifNode.condLoc);
    if (condExpr == NULL)
        return NULL;

    // Recurse into the else chain
    AstNode *otherwise = NULL;
    if (node->ifNode.elseNode != NULL) {
        otherwise = buildIfNode(cg, node->ifNode.elseNode);
        if (otherwise == NULL)
            return NULL;
    }

    return makeIfStmt(pool, loc, flgNone, condExpr, thenBlock, otherwise, NULL);
}

// Flushes the static run and appends the if/else-if/else chain for `node`
// to `stmts`.  Returns false after reporting an error.
static bool generateIf(CodegenCtx      *cg,
                        const CxymlNode *node,
                        AstNodeList     *stmts)
{
    flushStatic(cg, stmts); // if is a dynamic boundary

    AstNode *ifStmt = buildIfNode(cg, node);
    if (ifStmt == NULL)
        return false;

    insertAstNode(stmts, ifStmt);
    return true;
}

// ============================================================================
// For directive  —  dynamic boundary
//
// Generates:
//   for (var iterVar in rangeExpr) {
//       … body statements …
//   }
// ============================================================================

// Flushes the static run and appends `for (var x in expr) { body }`.
// Returns false after reporting an error.
static bool generateFor(CodegenCtx      *cg,
                         const CxymlNode *node,
                         AstNodeList     *stmts)
{
    MemPool       *pool = cg->ctx->pool;
    const FileLoc *loc  = &node->loc;

    // Loop variable declaration (no initialiser — bound by the for-range)
    AstNode *varDecl = makeVarDecl(pool, loc, flgNone,
                                   node->forNode.iterVar,
                                   NULL, NULL, NULL, NULL);

    // Range expression
    AstNode *rangeExpr = parseExpr(cg,
                                   node->forNode.iterExpr,
                                   strlen(node->forNode.iterExpr),
                                   &node->forNode.exprLoc);
    if (rangeExpr == NULL)
        return false;

    // Flush any outer static content accumulated before this for-loop FIRST.
    // The fold buffer is shared — if we build the body before flushing, outer
    // fragments (e.g. <table>, <thead>, <tbody>) would be appended to by the
    // body's own static content and then drained into the body block instead
    // of the outer statement list where they belong.
    flushStatic(cg, stmts);

    // Generate the loop body into a fresh statement list.
    // The fold buffer is now empty — body content starts a clean run.
    AstNodeList bodyStmts = {};

    for (const CxymlNode *child = node->forNode.body;
         child;
         child = (const CxymlNode *)child->next)
    {
        if (!generateNode(cg, child, &bodyStmts))
            return false;
    }
    flushStatic(cg, &bodyStmts); // flush trailing static inside body

    AstNode *bodyBlock = makeBlockStmt(pool, loc, bodyStmts.first, NULL, NULL);

    // Outer static was already flushed above — just insert the ForStmt.
    insertAstNode(stmts,
                  makeForStmt(pool, loc, flgNone,
                              varDecl, rangeExpr,
                              NULL,        // no filter condition
                              bodyBlock,
                              NULL));
    return true;
}

// ============================================================================
// Insert directive  <@insert view={{ expr }} />  —  dynamic boundary
//
// Generates:
//   (expr).render(os)
// ============================================================================

// Writes <@insert view={{ expr }} /> as a block:
// `var _cxymlN = expr; _cxymlN.setParent(this); _cxymlN.render(os)`.
// Returns false when the expression does not parse.
static bool generateInsert(CodegenCtx      *cg,
                           const CxymlNode *node,
                           AstNodeList     *stmts)
{
    MemPool       *pool    = cg->ctx->pool;
    StrPool       *strings = cg->ctx->strings;
    const FileLoc *loc     = &node->loc;

    AstNode *viewExpr = parseExpr(cg,
                                  node->insert.viewExpr,
                                  strlen(node->insert.viewExpr),
                                  &node->insert.viewExprLoc);
    if (viewExpr == NULL)
        return false;

    // Flush any static HTML accumulated before inserting the view
    flushStatic(cg, stmts);

    // 1. var _cxymlN = viewExpr
    cstring  varName = nextVarName(cg);
    AstNode *varDecl = makeVarDecl(pool, loc, flgNone, varName,
                                   NULL, viewExpr, NULL, NULL);

    // 2. _cxymlN.setParent(this)
    AstNode *varRef1         = makeIdentifier(pool, loc, varName, 0, NULL, NULL);
    AstNode *setParentIdent  = makeIdentifier(pool, loc,
                                              makeString(strings, "setParent"),
                                              0, NULL, NULL);
    AstNode *setParentMember = makeMemberExpr(pool, loc, flgNone,
                                              varRef1, setParentIdent, NULL, NULL);
    AstNode *thisArg         = makePath(pool, loc,
                                        makeString(strings, "this"),
                                        flgNone, NULL);
    AstNode *setParentCall   = makeCallExpr(pool, loc, setParentMember,
                                            thisArg, flgNone, NULL, NULL);
    AstNode *setParentStmt   = makeExprStmt(pool, loc, flgNone,
                                            setParentCall, NULL, NULL);

    // 3. _cxymlN.render(os)
    AstNode *varRef2     = makeIdentifier(pool, loc, varName, 0, NULL, NULL);
    AstNode *renderIdent = makeIdentifier(pool, loc,
                                          makeString(strings, "render"),
                                          0, NULL, NULL);
    AstNode *memberExpr  = makeMemberExpr(pool, loc, flgNone,
                                          varRef2, renderIdent, NULL, NULL);
    AstNode *renderCall  = makeCallExpr(pool, loc, memberExpr,
                                        deepCloneAstNode(pool, cg->osRef),
                                        flgNone, NULL, NULL);
    AstNode *renderStmt  = makeExprStmt(pool, loc, flgNone,
                                        renderCall, NULL, NULL);

    varDecl->next       = setParentStmt;
    setParentStmt->next = renderStmt;

    insertAstNode(stmts, makeBlockStmt(pool, loc, varDecl, NULL, NULL));
    return true;
}

// ============================================================================
// Node dispatch
// ============================================================================

static bool generateNode(CodegenCtx      *cg,
                          const CxymlNode *node,
                          AstNodeList     *stmts)
{
    switch (cxymlNodeKind(node)) {
        case CXYML_NODE_TEXT:
            return generateText(cg, node, stmts);

        case CXYML_NODE_INTERP:
            return generateInterp(cg, node, stmts);

        case CXYML_NODE_ELEMENT:
            if (node->element.isComponent)
                return generateComponent(cg, node, stmts);
            else
                return generateBuiltin(cg, node, stmts);

        case CXYML_NODE_FOR:
            return generateFor(cg, node, stmts);

        case CXYML_NODE_IF:
            return generateIf(cg, node, stmts);

        case CXYML_NODE_INSERT:
            return generateInsert(cg, node, stmts);
    }

    // unreachable
    assert(0 && "unknown CxymlNodeKind");
    return false;
}

// ============================================================================
// Check whether any dynamic interpolations exist in the tree
// ============================================================================

// True when the tree (siblings and descendants) writes anything through
// _xmlStream: an interpolation, a dynamic or interpolated attribute value,
// or an unnamed attribute on a built-in element.  When false the plugin
// does not declare _xmlStream.
static bool hasDynamicContent(const CxymlNode *node)
{
    for (; node != NULL; node = (const CxymlNode *)node->next) {
        switch (cxymlNodeKind(node)) {
            case CXYML_NODE_INTERP:
                return true;
            case CXYML_NODE_INSERT:
                break;
            case CXYML_NODE_ELEMENT:
                if (!node->element.isComponent) {
                    for (const CxymlAttr *attr = node->element.attrs; attr; attr = attr->next) {
                        if (attr->interpExpr != NULL || valueHasInterp(attr->value))
                            return true;
                    }
                }
                if (hasDynamicContent(node->element.children))
                    return true;
                break;
            case CXYML_NODE_IF:
                if (hasDynamicContent(node->ifNode.thenBody))
                    return true;
                if (node->ifNode.elseNode && hasDynamicContent(node->ifNode.elseNode))
                    return true;
                break;
            case CXYML_NODE_FOR:
                if (hasDynamicContent(node->forNode.body))
                    return true;
                break;
            case CXYML_NODE_TEXT:
                break;
        }
    }
    return false;
}

// ============================================================================
// Public entry point
// ============================================================================

// Public entry point; see state.h.  Declares `var _xmlStream =
// cxymlOutputStream(os)` when needed, generates every root node, and
// flushes the last static run.
AstNode *cxymlGenerate(CxyPluginContext *ctx,
                       const CxymlNode *tree,
                       AstNode         *osRef)
{
    if (tree == NULL || ctx == NULL || osRef == NULL) {
        if (ctx != NULL && ctx->L != NULL) {
            logError(ctx->L, builtinLoc(),
                     "cxyml: cxymlGenerate called with NULL argument(s)",
                     NULL);
        }
        return NULL;
    }

    bool hasDynamic = hasDynamicContent(tree);

    CodegenCtx cg = {
        .ctx          = ctx,
        .osRef        = osRef,
        .xmlStreamRef = NULL,
        .varCounter   = 0,
        .segments     = newDynArray(sizeof(const char *)),
    };

    AstNodeList stmts = {};

    if (hasDynamic) {
        const FileLoc *loc = &tree->loc;
        cstring xmlStreamName = makeString(ctx->strings, "_xmlStream");
        cg.xmlStreamRef = makeIdentifier(ctx->pool, loc, xmlStreamName, 0, NULL, NULL);

        AstNode *macroFn = makeIdentifier(ctx->pool, loc,
                                          makeString(ctx->strings,
                                                     "cxymlOutputStream"),
                                          0, NULL, NULL);
        AstNode *osArg = deepCloneAstNode(ctx->pool, osRef);
        AstNode *macroCall = makeMacroCallAstNode(ctx->pool, loc, flgNone,
                                                 macroFn, osArg, NULL);
        AstNode *decl = makeVarDecl(ctx->pool, loc, flgNone,
                                    xmlStreamName, NULL, macroCall, NULL, NULL);
        insertAstNode(&stmts, decl);
    }

    for (const CxymlNode *node = tree;
         node;
         node = (const CxymlNode *)node->next)
    {
        if (!generateNode(&cg, node, &stmts)) {
            freeDynArray(&cg.segments);
            return NULL;
        }
    }

    // Flush any trailing static content accumulated after the last dynamic node
    flushStatic(&cg, &stmts);
    freeDynArray(&cg.segments);

    return stmts.first;
}
