//
// Cxyml plugin - Parser
//
// Builds a CxymlNode tree from the token stream produced by the lexer.
//
// Grammar (simplified EBNF):
//
//   document     ::= node*
//   node         ::= element | insert | text | interp | for_dir | if_dir
//   element      ::= '<' tag attr* '/>'
//                  | '<' VOID_TAG attr* '>'                     (no children)
//                  | '<' RAW_TAG attr* '>' RAW_TEXT '</' RAW_TAG '>'
//                  | '<' tag attr* '>' node* '</' tag '>'
//   tag          ::= IDENT | '@' IDENT ':' IDENT               (action hook)
//   insert       ::= '<@insert' 'view' '=' interp ( '/>' | '>' ( '</@insert>' )? )
//   attr         ::= IDENT ( '=' ( STRING | interp ) )?  |  interp
//   text         ::= TEXT
//   interp       ::= INTERP_EXPR
//   for_dir      ::= CTRL_FOR IDENT IN INTERP_EXPR node* CTRL_END_FOR
//   if_dir       ::= CTRL_IF node* else_chain CTRL_END_IF
//   else_chain   ::= ( CTRL_ELSE_IF node* else_chain )?
//                  | ( CTRL_ELSE node* )?
//
//   VOID_TAG = area base br col embed hr img input link meta param source
//              track wbr;  RAW_TAG = script style
//
// Component vs built-in distinction:
//   Tags beginning with an uppercase letter are treated as custom components
//   (Uppercase = construct and call .render(os)), lowercase = HTML written
//   as strings.
//
// Errors: the first error stops the parse (p->failed) and cxymlParse
// returns NULL, so codegen never sees a half-built tree.
//
// Expression parsing is NOT done here - raw expression strings captured
// inside {{ }} are passed to cxyParseExpression() in the codegen phase.
//

#include "state.h"

#include <cxy/core/log.h>
#include <cxy/core/mempool.h>
#include <cxy/core/strpool.h>

#include <string.h>

// Internal parser context - stack allocated, not stored in CxymlState
typedef struct {
    CxymlLexer *lexer;
    MemPool    *pool;       // ctx->pool - allocations have AstNode lifetime
    StrPool    *strings;
    struct Log *L;
    u32         preserveWs; // > 0 inside <pre> / <textarea>
    bool        failed;     // an error was reported; stop parsing
} CxymlParser;

// ============================================================================
// Parser helpers
// ============================================================================

// Returns the next token without consuming it.
static CxymlToken parserPeek(CxymlParser *p)
{
    return cxymlLexerPeek(p->lexer);
}

// Consumes and returns the next token.
static CxymlToken parserNext(CxymlParser *p)
{
    return cxymlLexerNext(p->lexer);
}

// Returns true when the next token has the given type (not consumed).
static bool parserCheck(CxymlParser *p, CxymlTokenType type)
{
    return cxymlLexerCheck(p->lexer, type);
}

// Consumes the next token when it has the given type; `out` (may be NULL)
// receives it.  Returns true when it matched.
static bool parserMatch(CxymlParser *p, CxymlTokenType type, CxymlToken *out)
{
    return cxymlLexerMatch(p->lexer, type, out);
}

// Consumes the next token and requires the given type; on a mismatch the
// lexer logs "expected X but found Y" and the parse is marked failed.
// Returns true when it matched.
static bool parserExpect(CxymlParser *p, CxymlTokenType type, CxymlToken *out)
{
    if (cxymlLexerExpect(p->lexer, type, out))
        return true;
    p->failed = true;
    return false;
}

// Logs an error at `loc` (format and args as for logError) and marks the
// parse failed.  Always returns NULL so callers can `return parserError(...)`.
static void *parserError(CxymlParser      *p,
                         const FileLoc    *loc,
                         const char       *fmt,
                         const FormatArg  *args)
{
    logError(p->L, loc, fmt, args);
    p->failed = true;
    return NULL;
}

// True while parsing may go on: no error reported, and the next token is
// neither the end of input nor a lexer error.
static bool parserCanContinue(CxymlParser *p)
{
    if (p->failed)
        return false;
    if (parserCheck(p, CXYML_TOK_ERROR)) {
        p->failed = true; // the lexer already logged it
        return false;
    }
    return !parserCheck(p, CXYML_TOK_EOF);
}

// True when the next token starts a closing tag '</...'.  After peeking
// OPEN the lexer has moved past '<', so the raw next character tells.
static bool parserAtClosingTag(CxymlParser *p)
{
    return parserCheck(p, CXYML_TOK_OPEN) &&
           cxymlLexerPeekChar(p->lexer) == '/';
}

// Allocates a zeroed CxymlNode of `kind` at `loc` from the AstNode cache in
// ctx->pool.  sizeof(CxymlNode) == sizeof(AstNode) by design (union
// overlay); the tag field holds the CXYML_TAG_* sentinel for the kind.
static CxymlNode *allocNode(CxymlParser *p, CxymlNodeKind kind, FileLoc loc)
{
    CxymlNode *node = allocFromCacheOrPool(p->pool, memAstNode, sizeof(AstNode));
    memset(node, 0, sizeof(AstNode));

    switch (kind) {
        case CXYML_NODE_ELEMENT: node->tag = CXYML_TAG_ELEMENT; break;
        case CXYML_NODE_TEXT:    node->tag = CXYML_TAG_TEXT;    break;
        case CXYML_NODE_INTERP:  node->tag = CXYML_TAG_INTERP;  break;
        case CXYML_NODE_FOR:     node->tag = CXYML_TAG_FOR;     break;
        case CXYML_NODE_IF:      node->tag = CXYML_TAG_IF;      break;
        case CXYML_NODE_INSERT:  node->tag = CXYML_TAG_INSERT;  break;
    }

    node->loc = loc;
    return node;
}

// Interns the bytes of `tok` into the string pool and returns them
// NUL-terminated.  Tokens point into the source buffer, so everything kept
// in the tree is interned; the buffer may be freed after the parse.
static const char *internToken(CxymlParser *p, const CxymlToken *tok)
{
    return makeStringSized(p->strings, tok->start, tok->len);
}

// Folds the whitespace of a text run and interns the result.
//
// src, len     – the raw text
// trimLeading  – drop leading whitespace (also dropped when the text opens
//                with a newline, i.e. it is block indentation)
// trimTrailing – drop the single trailing space left after folding
// Every run of whitespace becomes one space.  Returns the interned text,
// which may be "".
static const char *normaliseText(CxymlParser *p,
                                  const char  *src,
                                  u32          len,
                                  bool         trimLeading,
                                  bool         trimTrailing)
{
    // Scratch buffer from the pool (freed with it).
    char  *buf  = allocFromMemPool(p->pool, len + 1);
    u32    out  = 0;
    // Start in whitespace-skipping mode only when the text opens with a
    // newline — that means it's block indentation and should be trimmed.
    // A text node that starts with a plain space (e.g. " and cxyml…"
    // immediately after a closing inline tag) carries a meaningful
    // inter-element space that must survive as a single space character.
    bool   inWs = trimLeading ||
                  (len > 0 && (src[0] == '\n' || src[0] == '\r'));

    for (u32 i = 0; i < len; i++) {
        char c = src[i];
        if (isAsciiSpace(c)) {
            if (!inWs) {
                buf[out++] = ' ';
                inWs       = true;
            }
        }
        else {
            buf[out++] = c;
            inWs       = false;
        }
    }

    if (trimTrailing && out > 0 && buf[out - 1] == ' ')
        out--;

    buf[out] = '\0';
    return makeStringSized(p->strings, buf, out);
}

// True when the text ends in whitespace that has no line break in it, i.e.
// a space typed between two inline items ("Spent {{ if x }}").
static bool endsWithInlineSpace(const char *src, u32 len)
{
    if (len == 0 || !isAsciiSpace(src[len - 1]))
        return false;
    for (u32 i = len; i > 0 && isAsciiSpace(src[i - 1]); i--) {
        if (src[i - 1] == '\n' || src[i - 1] == '\r')
            return false;
    }
    return true;
}

// True when the next token is a control directive ({{ if }}, {{ for }},
// {{ else }}, {{ /if }} ...).
static bool parserAtDirective(CxymlParser *p)
{
    switch (parserPeek(p).type) {
        case CXYML_TOK_CTRL_FOR:
        case CXYML_TOK_CTRL_END_FOR:
        case CXYML_TOK_CTRL_IF:
        case CXYML_TOK_CTRL_ELSE_IF:
        case CXYML_TOK_CTRL_ELSE:
        case CXYML_TOK_CTRL_END_IF:
            return true;
        default:
            return false;
    }
}

// Links `child` after `*tail` (or makes it the head) in a sibling list.
static void appendChild(CxymlNode **head, CxymlNode **tail, CxymlNode *child)
{
    if (*tail) {
        (*tail)->next = (AstNode *)child;
        *tail         = child;
    }
    else {
        *head = *tail = child;
    }
}

// ============================================================================
// Attribute parsing
// ============================================================================

// Parses one attribute inside a tag:
//   attr ::= IDENT ('=' (STRING | interp))?  |  interp
// An unnamed {{ expr }} gives name == NULL and interpExpr set; a name with
// no value is a flag (value and interpExpr both NULL).  A quoted value is
// kept as written (codegen escapes it and expands any {{ }} inside).
// Returns the attribute, or NULL after reporting an error.
static CxymlAttr *parseAttr(CxymlParser *p)
{
    // Custom dynamic attribute: {{ expr }} without a name
    if (parserCheck(p, CXYML_TOK_INTERP_EXPR)) {
        CxymlToken exprTok = parserNext(p);
        CxymlAttr *attr    = callocFromMemPool(p->pool, 1, sizeof(CxymlAttr));
        attr->name         = NULL; // signals custom attribute expression
        attr->interpExpr   = internToken(p, &exprTok);
        attr->valueLoc     = exprTok.loc;
        return attr;
    }

    CxymlToken nameTok;
    if (!parserExpect(p, CXYML_TOK_IDENT, &nameTok))
        return NULL;

    CxymlAttr *attr  = callocFromMemPool(p->pool, 1, sizeof(CxymlAttr));
    attr->name       = internToken(p, &nameTok);
    attr->nameLoc    = nameTok.loc;

    if (!parserMatch(p, CXYML_TOK_EQUALS, NULL)) {
        // Boolean flag attribute - no value
        return attr;
    }

    // Value is either a quoted string or an interpolation
    CxymlToken valTok = parserPeek(p);

    if (valTok.type == CXYML_TOK_STRING) {
        parserNext(p); // consume
        attr->value    = internToken(p, &valTok);
        attr->valueLoc = valTok.loc;
    }
    else if (valTok.type == CXYML_TOK_INTERP_EXPR) {
        parserNext(p); // consume
        attr->interpExpr = internToken(p, &valTok);
        attr->valueLoc   = valTok.loc;
    }
    else {
        return parserError(p, &valTok.loc,
                           "cxyml: expected a quoted string or '{{{{ expr }}' "
                           "as the value of '{s}'",
                           (FormatArg[]){{.s = attr->name}});
    }

    return attr;
}

// Parses attributes up to the '>' or '/' that ends the tag.
// Returns the first attribute (siblings via ->next), or NULL when there are
// none or after an error (check p->failed).
static CxymlAttr *parseAttrs(CxymlParser *p)
{
    CxymlAttr *head = NULL;
    CxymlAttr *tail = NULL;

    while (!parserCheck(p, CXYML_TOK_CLOSE) &&
           !parserCheck(p, CXYML_TOK_SLASH) &&
           parserCanContinue(p))
    {
        CxymlAttr *attr = parseAttr(p);
        if (attr == NULL)
            return NULL;

        if (tail) {
            tail->next = attr;
            tail       = attr;
        }
        else {
            head = tail = attr;
        }
    }
    return head;
}

// ============================================================================
// Node parsing  (forward declaration for recursion)
// ============================================================================

static CxymlNode *parseNode(CxymlParser *p, bool hasPrev);

// ============================================================================
// Element parsing
// ============================================================================

// Parses the rest of an <@insert ...> directive; the '<' and the name have
// been consumed (openTok is the '<').
//   insert ::= '<@insert' 'view' '=' interp ( '/>' | '>' ( '</@insert>' )? )
// `view={{ expr }}` is the only attribute allowed.  A following closing tag
// is consumed only when it is '</@insert>'.
// Returns a CXYML_NODE_INSERT node, or NULL after reporting an error.
static CxymlNode *parseInsertDirective(CxymlParser *p, CxymlToken openTok)
{
    CxymlAttr *attrs = parseAttrs(p);
    if (p->failed)
        return NULL;

    const char *viewExpr    = NULL;
    FileLoc     viewExprLoc = openTok.loc;

    for (CxymlAttr *attr = attrs; attr; attr = attr->next) {
        if (attr->name != NULL && strcmp(attr->name, "view") == 0 &&
            attr->interpExpr != NULL && viewExpr == NULL)
        {
            viewExpr    = attr->interpExpr;
            viewExprLoc = attr->valueLoc;
            continue;
        }
        const FileLoc *loc = attr->name ? &attr->nameLoc : &attr->valueLoc;
        return parserError(p, loc,
                           "cxyml: <@insert> takes only one attribute, "
                           "'view={{{{ expr }}'",
                           NULL);
    }

    if (viewExpr == NULL) {
        return parserError(p, &openTok.loc,
                           "cxyml: <@insert> requires a 'view={{{{ expr }}' attribute",
                           NULL);
    }

    // Self-closing: '/>'
    if (parserMatch(p, CXYML_TOK_SLASH, NULL)) {
        if (!parserExpect(p, CXYML_TOK_CLOSE, NULL))
            return NULL;
    }
    else {
        if (!parserExpect(p, CXYML_TOK_CLOSE, NULL))
            return NULL;

        // Optional '</@insert>': consume it only when it really is one.
        if (parserAtClosingTag(p)) {
            const CxymlLexer *l = p->lexer;
            if ((size_t)(l->end - l->cur) >= 8 &&
                memcmp(l->cur, "/@insert", 8) == 0)
            {
                parserNext(p); // '<'
                parserNext(p); // '/'
                if (!parserExpect(p, CXYML_TOK_IDENT, NULL) ||
                    !parserExpect(p, CXYML_TOK_CLOSE, NULL))
                    return NULL;
            }
        }
    }

    CxymlNode *node          = allocNode(p, CXYML_NODE_INSERT, openTok.loc);
    node->insert.viewExpr    = viewExpr;
    node->insert.viewExprLoc = viewExprLoc;
    return node;
}

// Parses an element starting at its '<'.
//   element ::= '<' tag attr* ( '/>' | '>' node* '</' tag '>' )
// A void tag (br, img, input, ...) ends at its '>' with no children.  The
// content of <script> and <style> is read as raw text.  Inside <pre> and
// <textarea> static text keeps its whitespace.  `<@id:tag>` sets actionId;
// `<@insert>` is handed to parseInsertDirective.
// Returns the element node, or NULL after reporting an error (a missing or
// mismatched closing tag is an error).
static CxymlNode *parseElement(CxymlParser *p)
{
    CxymlToken openTok;
    if (!parserExpect(p, CXYML_TOK_OPEN, &openTok))
        return NULL;

    if (cxymlLexerPeekChar(p->lexer) == '/') {
        return parserError(p, &openTok.loc,
                           "cxyml: closing tag has no matching opening tag",
                           NULL);
    }

    CxymlToken tagTok;
    if (!parserExpect(p, CXYML_TOK_IDENT, &tagTok))
        return NULL;

    const char *rawTag = internToken(p, &tagTok);
    if (strcmp(rawTag, "@insert") == 0)
        return parseInsertDirective(p, openTok);

    const char *actionId = NULL;
    const char *tag      = rawTag;

    // Check for @action:tag syntax
    if (rawTag[0] == '@') {
        const char *colon = strchr(rawTag, ':');
        if (colon != NULL && colon > rawTag + 1 && *(colon + 1) != '\0') {
            actionId = makeStringSized(p->strings, rawTag + 1, (u32)(colon - (rawTag + 1)));
            tag      = makeString(p->strings, colon + 1);
        }
    }

    CxymlNode *node              = allocNode(p, CXYML_NODE_ELEMENT, openTok.loc);
    node->element.tag            = tag;
    node->element.actionId       = actionId;
    node->element.isComponent    = (tag[0] >= 'A' && tag[0] <= 'Z');
    node->element.attrs          = parseAttrs(p);
    if (p->failed)
        return NULL;

    // Self-closing:  '/>'
    if (parserMatch(p, CXYML_TOK_SLASH, NULL)) {
        if (!parserExpect(p, CXYML_TOK_CLOSE, NULL))
            return NULL;
        node->element.selfClosing = true;
        return node;
    }

    // Opening tag closed with '>'
    if (!parserExpect(p, CXYML_TOK_CLOSE, NULL))
        return NULL;

    bool builtin = !node->element.isComponent;

    // Void element written without '/>': it has no children.  An explicit
    // '</tag>' right after it (XHTML style, `<br></br>`) is accepted.
    if (builtin && cxymlIsVoidTag(tag)) {
        node->element.selfClosing = true;
        if (parserAtClosingTag(p)) {
            const CxymlLexer *l   = p->lexer;
            size_t            len = strlen(rawTag);
            if ((size_t)(l->end - l->cur) > len + 1 &&
                strncmp(l->cur + 1, rawTag, len) == 0 &&
                (l->cur[len + 1] == '>' || isAsciiSpace(l->cur[len + 1])))
            {
                parserNext(p); // '<'
                parserNext(p); // '/'
                if (!parserExpect(p, CXYML_TOK_IDENT, NULL) ||
                    !parserExpect(p, CXYML_TOK_CLOSE, NULL))
                    return NULL;
            }
        }
        return node;
    }

    CxymlNode *childHead = NULL;
    CxymlNode *childTail = NULL;

    // <script> / <style>: the content is raw text up to the closing tag.
    if (builtin && cxymlIsRawTextTag(tag)) {
        CxymlToken raw = cxymlLexerRawText(p->lexer, tag);
        if (raw.type == CXYML_TOK_ERROR) {
            p->failed = true;
            return NULL;
        }
        if (raw.len > 0) {
            CxymlNode *text  = allocNode(p, CXYML_NODE_TEXT, raw.loc);
            text->text.value = internToken(p, &raw);
            appendChild(&childHead, &childTail, text);
        }
    }

    bool preformatted = builtin && cxymlIsPreformattedTag(tag);
    if (preformatted)
        p->preserveWs++;

    bool closed = false;
    while (parserCanContinue(p)) {
        if (parserAtClosingTag(p)) {
            // '</tag>' - consume OPEN, SLASH, IDENT, CLOSE
            parserNext(p); // consume OPEN
            parserNext(p); // consume '/'

            CxymlToken closingTag;
            if (!parserExpect(p, CXYML_TOK_IDENT, &closingTag))
                break;

            const char *closingName = internToken(p, &closingTag);
            if (closingName != rawTag && closingName != tag) {
                parserError(p, &closingTag.loc,
                            "cxyml: mismatched closing tag: expected '</{s}>' but found '</{s}>'",
                            (FormatArg[]){{.s = rawTag}, {.s = closingName}});
                break;
            }

            if (!parserExpect(p, CXYML_TOK_CLOSE, NULL))
                break;

            closed = true;
            break;
        }

        CxymlNode *child = parseNode(p, childTail != NULL);
        if (child == NULL)
            continue; // discarded node (whitespace-only text, comment) or error

        appendChild(&childHead, &childTail, child);
    }

    if (preformatted)
        p->preserveWs--;

    if (!closed) {
        if (!p->failed) {
            parserError(p, &openTok.loc,
                        "cxyml: <{s}> is not closed; expected '</{s}>'",
                        (FormatArg[]){{.s = rawTag}, {.s = rawTag}});
        }
        return NULL;
    }

    node->element.children = childHead;
    return node;
}

// ============================================================================
// Text / interpolation node parsing
// ============================================================================

// Parses a TEXT token into a text node.
//
// hasPrev – the text follows a sibling in the same body; its leading space
//           is then kept (inline content), else trimmed (indentation).
// Whitespace is folded to single spaces.  A trailing space is kept before
// an interpolation or an opening tag, and before a control directive when
// that space is on the same line ("Spent {{ if x }}$5{{ /if }}").
// Inside <pre>/<textarea> the text is kept exactly as written.
// Returns the node, or NULL when the text folds to nothing.
static CxymlNode *parseTextNode(CxymlParser *p, bool hasPrev)
{
    CxymlToken tok = parserNext(p);

    if (p->preserveWs > 0) {
        CxymlNode *node  = allocNode(p, CXYML_NODE_TEXT, tok.loc);
        node->text.value = internToken(p, &tok);
        return node;
    }

    // Preserve trailing space when the next token is an interpolation or a
    // child opening tag so that "Built with <a>Cxy</a> and" renders with
    // spaces on both sides and not "withCxy".  A closing tag '</' ends the
    // parent element, so surrounding whitespace is trimmed there.
    bool nextIsOpen   = parserCheck(p, CXYML_TOK_OPEN) && !parserAtClosingTag(p);
    bool nextIsInterp = parserCheck(p, CXYML_TOK_INTERP_EXPR);
    bool inlineSpace  = endsWithInlineSpace(tok.start, tok.len) &&
                        parserAtDirective(p);
    bool trimTrailing = !nextIsInterp && !nextIsOpen && !inlineSpace;
    // Leading space is only meaningful when the text follows a sibling node
    // (inline content); at the start of a body it is just indentation.
    bool trimLeading = !hasPrev;
    const char *normalised =
        normaliseText(p, tok.start, tok.len, trimLeading, trimTrailing);

    // Whitespace-only text: keep as a single space when sitting between inline
    // content, e.g. "{{ a }} {{ b }}" or "{{ a }} {{ if b }}" must emit a
    // space.  Otherwise discard it.
    if (normalised[0] == '\0') {
        if (nextIsInterp || (hasPrev && inlineSpace))
            normalised = makeStringSized(p->strings, " ", 1);
        else
            return NULL;
    }

    CxymlNode *node  = allocNode(p, CXYML_NODE_TEXT, tok.loc);
    node->text.value = normalised;
    return node;
}

// Parses an INTERP_EXPR token into an interpolation node holding the raw
// expression text.  Returns the node.
static CxymlNode *parseInterpNode(CxymlParser *p)
{
    CxymlToken tok = parserNext(p); // CXYML_TOK_INTERP_EXPR
    CxymlNode *node = allocNode(p, CXYML_NODE_INTERP, tok.loc);
    node->interp.expr    = internToken(p, &tok);
    node->interp.exprLoc = tok.loc;
    return node;
}

// ============================================================================
// Helper: collect sibling nodes into a linked list until a stop condition.
// ============================================================================

// Stop-condition callback: returns true when the current peek token should
// terminate the body collection loop.
typedef bool (*BodyStopFn)(CxymlParser *p);

// Parses nodes until `shouldStop` is true, a closing tag '</' is next, the
// input ends or an error is reported.  Does NOT consume the stopping token.
// Returns the first node (siblings via ->next), or NULL for an empty body.
static CxymlNode *parseBody(CxymlParser *p, BodyStopFn shouldStop)
{
    CxymlNode *head = NULL;
    CxymlNode *tail = NULL;

    while (!shouldStop(p) && !parserAtClosingTag(p) && parserCanContinue(p)) {
        CxymlNode *child = parseNode(p, tail != NULL);
        if (child == NULL)
            continue;
        appendChild(&head, &tail, child);
    }

    return head;
}

// Requires the token that closes a directive (`endType`).  When something
// else is next, reports that the directive opened at `openLoc` is not
// closed, naming what was found instead.  Returns true when it matched.
static bool expectDirectiveEnd(CxymlParser    *p,
                               CxymlTokenType  endType,
                               const char     *directive,
                               const FileLoc  *openLoc)
{
    if (p->failed)
        return false;
    if (parserMatch(p, endType, NULL))
        return true;

    const char *found = parserAtClosingTag(p) ? "a closing tag"
                                              : cxymlTokenName(parserPeek(p).type);
    parserError(p, openLoc,
                "cxyml: {s} is not closed: expected {s} before {s}",
                (FormatArg[]){{.s = directive},
                              {.s = cxymlTokenName(endType)},
                              {.s = found}});
    return false;
}

// ============================================================================
// For directive   {{ for var in expr }} … {{ /for }}
// ============================================================================

// Body stop condition for a for loop: {{ /for }}.
static bool stopAtEndFor(CxymlParser *p)
{
    return parserCheck(p, CXYML_TOK_CTRL_END_FOR);
}

// Parses {{ for var in expr }} body {{ /for }}; the next token is CTRL_FOR.
// Returns a CXYML_NODE_FOR node, or NULL after reporting an error.
static CxymlNode *parseForDirective(CxymlParser *p)
{
    CxymlToken forTok;
    if (!parserExpect(p, CXYML_TOK_CTRL_FOR, &forTok))
        return NULL;

    // Loop variable identifier  (produced by the lexer's FOR_VAR mode)
    CxymlToken varTok;
    if (!parserExpect(p, CXYML_TOK_IDENT, &varTok))
        return NULL;

    // Structural 'in' keyword  (produced by the lexer's FOR_IN mode)
    if (!parserExpect(p, CXYML_TOK_IN, NULL))
        return NULL;

    // Range expression  (produced by the lexer's FOR_EXPR mode)
    CxymlToken exprTok;
    if (!parserExpect(p, CXYML_TOK_INTERP_EXPR, &exprTok))
        return NULL;

    // Body nodes until {{ /for }}
    CxymlNode *body = parseBody(p, stopAtEndFor);

    if (!expectDirectiveEnd(p, CXYML_TOK_CTRL_END_FOR, "'{{ for }}'", &forTok.loc))
        return NULL;

    CxymlNode *node          = allocNode(p, CXYML_NODE_FOR, forTok.loc);
    node->forNode.iterVar    = internToken(p, &varTok);
    node->forNode.iterExpr   = internToken(p, &exprTok);
    node->forNode.exprLoc    = exprTok.loc;
    node->forNode.body       = body;
    return node;
}

// ============================================================================
// If directive   {{ if cond }} … {{ else if cond }} … {{ else }} … {{ /if }}
//
// parseIfBranchDirective() handles all three branch kinds:
//
//   CTRL_IF       → condition from token payload, recurse for else chain
//   CTRL_ELSE_IF  → same
//   CTRL_ELSE     → condition = NULL, consume body until CTRL_END_IF
//
// The function is called recursively to build the else-if / else chain as a
// linked list of CXYML_NODE_IF nodes via the elseNode pointer.
// ============================================================================

// Body stop condition for an if / else-if branch.
static bool stopAtIfBranch(CxymlParser *p)
{
    return parserCheck(p, CXYML_TOK_CTRL_ELSE_IF) ||
           parserCheck(p, CXYML_TOK_CTRL_ELSE)    ||
           parserCheck(p, CXYML_TOK_CTRL_END_IF);
}

// Body stop condition for an else branch.
static bool stopAtEndIf(CxymlParser *p)
{
    return parserCheck(p, CXYML_TOK_CTRL_END_IF);
}

// Forward declaration so parseIfBranchDirective can call itself recursively.
static CxymlNode *parseIfBranchDirective(CxymlParser *p, const FileLoc *ifLoc);

// Parses one if / else-if / else branch plus any following branches; the
// next token is CTRL_IF, CTRL_ELSE_IF or CTRL_ELSE.  `ifLoc` is the
// location of the opening {{ if }} (NULL for the {{ if }} itself), used to
// report a missing {{ /if }}.
// Returns a CXYML_NODE_IF node (next branch via ifNode.elseNode), or NULL
// after reporting an error.
static CxymlNode *parseIfBranchDirective(CxymlParser *p, const FileLoc *ifLoc)
{
    CxymlToken tok = parserNext(p); // consume CTRL_IF / CTRL_ELSE_IF / CTRL_ELSE
    if (ifLoc == NULL)
        ifLoc = &tok.loc;

    // Extract condition from token payload (CTRL_ELSE has none)
    const char *condition = NULL;
    FileLoc     condLoc   = tok.loc;

    if (tok.type == CXYML_TOK_CTRL_IF || tok.type == CXYML_TOK_CTRL_ELSE_IF) {
        if (tok.len == 0) {
            return parserError(p, &tok.loc,
                               "cxyml: empty condition in '{{{{ if }}' / '{{{{ else if }}'",
                               NULL);
        }
        condition = internToken(p, &tok);
        condLoc   = tok.loc;
    }

    // Parse body nodes — stop condition depends on which branch kind this is.
    BodyStopFn stopFn = (tok.type == CXYML_TOK_CTRL_ELSE) ? stopAtEndIf
                                                           : stopAtIfBranch;
    CxymlNode *body = parseBody(p, stopFn);
    if (p->failed)
        return NULL;

    // Build the node before recursing so its address is stable.
    CxymlNode *node         = allocNode(p, CXYML_NODE_IF, tok.loc);
    node->ifNode.condition  = condition;
    node->ifNode.condLoc    = condLoc;
    node->ifNode.thenBody   = body;
    node->ifNode.elseNode   = NULL;

    // Recurse into the next branch or consume the closing {{ /if }}.
    if (tok.type != CXYML_TOK_CTRL_ELSE &&
        (parserCheck(p, CXYML_TOK_CTRL_ELSE_IF) || parserCheck(p, CXYML_TOK_CTRL_ELSE)))
    {
        node->ifNode.elseNode = parseIfBranchDirective(p, ifLoc);
        if (node->ifNode.elseNode == NULL)
            return NULL;
    }
    else if (!expectDirectiveEnd(p, CXYML_TOK_CTRL_END_IF, "'{{ if }}'", ifLoc)) {
        return NULL;
    }

    return node;
}

// ============================================================================
// Top-level node dispatch
// ============================================================================

// Parses the next node of any kind.
//
// hasPrev – a sibling precedes it in the same body (see parseTextNode).
// Returns the node; NULL for something that produces no node (a comment,
// whitespace-only text, the end of input) or after reporting an error
// (check p->failed).
static CxymlNode *parseNode(CxymlParser *p, bool hasPrev)
{
    CxymlToken peek = parserPeek(p);

    switch (peek.type) {
        case CXYML_TOK_OPEN:
            return parseElement(p);

        case CXYML_TOK_TEXT:
            return parseTextNode(p, hasPrev);

        case CXYML_TOK_DOCTYPE: {
            CxymlToken tok = parserNext(p);
            CxymlNode *node = allocNode(p, CXYML_NODE_TEXT, tok.loc);
            node->text.value = internToken(p, &tok);
            return node;
        }

        case CXYML_TOK_INTERP_EXPR:
            return parseInterpNode(p);

        case CXYML_TOK_COMMENT:
            // Discard comments silently
            parserNext(p);
            return NULL;

        // ---- Control-flow directives ----
        case CXYML_TOK_CTRL_FOR:
            return parseForDirective(p);

        case CXYML_TOK_CTRL_IF:
            return parseIfBranchDirective(p, NULL);

        // These close their parent directive's body — never consumed here.
        // They only reach parseNode() at the document root or inside an
        // element where they don't belong.
        case CXYML_TOK_CTRL_ELSE_IF:
        case CXYML_TOK_CTRL_ELSE:
        case CXYML_TOK_CTRL_END_IF:
        case CXYML_TOK_CTRL_END_FOR:
            parserNext(p);
            return parserError(p, &peek.loc,
                               "cxyml: {s} without a matching opening directive",
                               (FormatArg[]){{.s = cxymlTokenName(peek.type)}});

        case CXYML_TOK_EOF:
            return NULL;

        case CXYML_TOK_ERROR:
            p->failed = true; // already logged by the lexer
            return NULL;

        default:
            parserNext(p);
            return parserError(p, &peek.loc,
                               "cxyml: unexpected {s} in content",
                               (FormatArg[]){{.s = cxymlTokenName(peek.type)}});
    }
}

// ============================================================================
// Public API
// ============================================================================

// Parses a complete markup document.
//
// lexer   – initialised over the markup (cxymlLexerInit)
// pool    – allocations for nodes, attributes and scratch text
// strings – pool for interned strings (all strings kept in the tree)
// L       – log for diagnostics
// Returns the first root node (siblings via ->next), or NULL for empty
// markup or after an error (already logged).  The source buffer is not
// referenced by the tree and may be freed afterwards.
CxymlNode *cxymlParse(CxymlLexer *lexer,
                      MemPool    *pool,
                      StrPool    *strings,
                      struct Log *L)
{
    CxymlParser p_ = {.lexer = lexer, .pool = pool, .strings = strings, .L = L};
    CxymlParser *p = &p_;
    CxymlNode *head = NULL;
    CxymlNode *tail = NULL;

    while (parserCanContinue(p)) {
        CxymlNode *node = parseNode(p, tail != NULL);
        if (node == NULL)
            continue; // whitespace-only text or comment - skip
        appendChild(&head, &tail, node);
    }

    return p->failed ? NULL : head;
}
