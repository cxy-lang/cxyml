# cxyml template guide

cxyml is a Cxy compiler plugin. You write HTML-like markup inside `cxyml::render("""...""")`, and at compile time the plugin
turns it into plain Cxy statements that write HTML to an `OutputStream`. Nothing is parsed at run time.

This guide describes what the plugin in `src/plugin/` and the runtime in `src/view.cxy` actually do. The examples come from
ui-kit and migent.

---

## 1. Setup

```cxy
import plugin "cxyml" as cxyml          // the compile-time plugin
import { View, RenderScope, when } from "@cxyml"     // runtime: View, ViewBase, RenderScope, dispatch, when, htmlEscape, ...
```

A template lives inside a method that has an `os: &OutputStream` and a `scope: &const RenderScope?` in scope. Normally that is
`render`, and every override repeats the default `= null`:

```cxy
pub class Badge: SsrPageComponent {
    _props: BadgeProps

    func `init`(props: BadgeProps) { _props = &&props }

    @override
    func render(os: &OutputStream, scope: &const RenderScope? = null): void {
        cxyml::render("""
            <span {{ HxClass("ui-badge", &_props.className) }} {{ HxVariant(&_props.variant) }}>{{ if _props.text != null }}{{ _props.text }}{{ /if }}</span>
        """)
    }
}
```

`render` can be called in three ways:

| Call | Stream used |
|------|-------------|
| `cxyml::render("""<markup>""")` | the identifier `os` |
| `cxyml::render(out, """<markup>""")` | `out`, which must be a plain identifier or path |
| `cxyml::render(out, sc, """<markup>""")` | `out`, with `sc` as the render scope instead of `scope` (same rules) |
| `cxyml::render("file.cxyml")` | `os`, with the markup read from `file.cxyml` |

- **Stream argument.** The stream argument cannot be a call or another expression. The plugin copies it into every write, so an
  expression would run once per write. Store it in a variable first.
- **Markup argument.** The markup must be a string literal.
- **File templates.** A literal ending in `.cxyml` is loaded from that path, relative to the directory of the `.cxy` file that
  makes the call. Each file is parsed once per compiler run.

For components, `<@insert>` and `<@record:...>` the plugin emits code that uses `this` and `scope` (section 11). Templates that
use any of them must therefore sit in a method of a `ViewBase` subclass with `scope` in scope (or name it). A template without
them only needs `os`.

---

## 2. Elements and text

- **Lowercase tags** are written out as HTML: `<div>`, `<ui-tabs>`, `<svg>`, `<path>`. Tag names may contain letters, digits,
  `_`, `-`, `.` and `:`.
- **Uppercase tags** are components (section 5).
- **Void elements** (`area base br col embed hr img input link meta param source track wbr`) never have children. They may be
  written `<input ...>` or `<input ... />` (an XHTML-style `</input>` straight after is accepted), and are always written out as
  `<input ... />`.
- **Other empty elements** may be written `<div />`: the plugin writes `<div></div>`, since browsers ignore the `/` on a
  non-void element.
- **Closing tags must match.** A mismatched or stray closing tag is a compile error, and so is an element still open at the
  end of the template (`<div> is not closed; expected '</div>'`).
- **`<script>` and `<style>` are raw text.** Their content is copied as written up to the closing tag: `<` does not start a
  tag, `{{` is not interpolated, whitespace is kept.
- **Comments and DOCTYPE.** `<!-- comments -->` are removed at compile time. `<!DOCTYPE html>` is written as-is.
- **Static text** is written as it is, so entities such as `&middot;` or `&rarr;` pass through.

### Whitespace

Static text is normalised at compile time:

- Runs of whitespace collapse to a single space.
- Text that starts with a newline (indentation) loses its leading whitespace.
- The first text in a body loses its leading whitespace.
- Trailing whitespace is kept when the next thing is a `{{ expr }}` or an opening tag. Before a directive (`{{ if }}`,
  `{{ for }}`, `{{ else }}`, `{{ /if }}`, `{{ /for }}`) it is kept only when it has no line break: `Spent {{ if x }}$5{{ /if }}`
  renders `Spent $5`, while a directive on its own line loses the indentation before it. Before a closing tag it is dropped.
- Whitespace-only text between tags is dropped. Between two `{{ expr }}` it becomes one space, and so does a same-line space
  between an item and a directive.
- In `<pre>` and `<textarea>` static text is kept exactly as written. Interpolated values are never changed.

---

## 3. Interpolation: `{{ expr }}`

Anything between `{{` and `}}` is a Cxy expression. The compiler parses it in the scope of the method, so fields, locals,
calls, `f"..."` strings and `*opt` all work.

```cxy
<span class="migent-row-meta migent-mono">{{ _meta }}</span>
<link rel="stylesheet" href={{url.0}} />
<p>{{ strOrDefault(&_props.prevLabel, "Previous") }}</p>
```

### Escaping

When the template has any dynamic content, the plugin declares
`var _xmlStream = CxymlOutputStream(os)`. `{{ expr }}` in text and `name={{ expr }}` attributes both write through
`_xmlStream << expr`. This stream replaces the five special characters:

| Character | Written as |
|-----------|------------|
| `&` | `&amp;` |
| `<` | `&lt;` |
| `>` | `&gt;` |
| `"` | `&quot;` |
| `'` | `&#39;` |

Whatever the value writes is escaped. That includes types with a `str(os)` method, such as ui-kit's `FmtNum`. A view written
this way is escaped too, so it shows up as text; use `<@insert>` to render a view.

What escaping does not cover:

- **URLs.** `href={{ url }}` is HTML-escaped, but `javascript:` URLs pass through. Check URLs yourself, as ui-kit does with
  `isSafeUrl(...)` before it writes an `href`. (cxyml's own `isSafeUrl(strview)` is used by the built-in element classes.)
- **Event handlers.** The browser decodes entities in `on*=` values before it runs them, so a dynamic value there
  (`onclick={{ x }}`, or `{{ }}` inside a quoted `on*` value) is a compile error. Pass data in a `data-*` attribute.
- **Script and style.** Their content is raw text, so `{{ }}` is not expanded there at all.
- **Unnamed attribute writers with only `str(os)`** (section 7) are written raw: such a writer must escape what it writes.

### Limits

- **Braces.** The `}}` that ends an expression is found by counting `{` and `}` and skipping string and character literals, so
  `{{ f(x, {}) }}`, `{{ x == "{" }}` and `{{ "}}" }}` all work.

---

## 4. Attributes

| Form | Example | Output |
|------|---------|--------|
| Static | `class="ui-btn"` or `class='ui-btn'` | ` class="ui-btn"`; a `"` inside becomes `&quot;` |
| Quoted with `{{ }}` | `class="ui-btn {{ extra }}"` | ` class="ui-btn ` + escaped value + `"` |
| Dynamic | `aria-label={{ label }}` | ` aria-label="` + escaped value + `"` |
| Flag | `required`, `data-dialog-close` | ` required` |
| Unnamed expression | `{{ HxClass("ui-tabs", &_props.className) }}` | see section 7 |

- **Interpolation inside quotes** works on built-in elements: each `{{ expr }}` is escaped. Directives (`{{ if }}` ...) are not
  allowed inside a quoted value.
- **Static values** are written as typed (entities such as `&amp;` pass through), except that `"` becomes `&quot;`, so a
  single-quoted value with `"` in it no longer breaks the tag.

---

## 5. Components

An uppercase tag creates an object and renders it. This markup:

```cxy
<Badge props={{ _badge }} />
```

becomes:

```cxy
{
    var _cxyml0 = Badge(_badge)
    var _cxyml0Scope = cxymlRenderScope!(this, scope)    // RenderScope(this, scope), on the stack
    _cxyml0.render(os, &_cxyml0Scope)
}
```

- **Attributes are positional constructor arguments, in the order written.** The names are ignored:
  `<Icon name="menu" size={{16}} />` becomes `Icon("menu", 16)`, which matches `init(name: String, size: u64, ...)`.
- **Use one props struct.** ui-kit and migent therefore give each component a single `props` struct:
  `<Card props={{ projects }} />`, `<PageHeader props={{ header }} />`.
- **Static values** become plain string literals (`"menu"`); `{{ }}` values are passed as written. To pass a reference, write it:
  `<PaginationNav props={{ &_props }} />`.
- **Compile errors, not dropped:** flag attributes, unnamed `{{ }}` attributes, `{{ }}` inside a quoted value, and children of
  a component (`<Card><p>x</p></Card>`). To pass content into a component, pass views in its props and `<@insert>` them
  (section 6). To pass literal text that contains `{{`, use an expression: `excerpt={{ "Using {{ }}" }}`.
- **The scope goes down.** The component renders in a frame for `this`, so its `scope.view` is this view and its
  `scope.root` the response root. `<@record>` relies on this.

---

## 6. Inserting a view: `<@insert view={{ expr }} />`

`<@insert>` renders a view that already exists, such as a field, a prop, or a loop element:

```cxy
<main class="ui-shell-content">{{ if _props.content != null }}<@insert view={{ _props.content }} />{{ /if }}</main>
```

It becomes `{ var _cxymlN = cxymlInsertView!(expr); var _cxymlNScope = cxymlRenderScope!(this, scope); _cxymlN.render(os, &_cxymlNScope) }`.
`insertView` takes an owner of the view's shared handle (no copy), so `expr` may be a `&const View` borrowed from props.

- The `view={{ ... }}` attribute is required. Without it you get the error `<@insert> requires a 'view={{ expr }}' attribute`.
- It takes no other attribute: any other (named or unnamed) is a compile error.
- Write it self-closing, `<@insert view={{ v }}>`, or `<@insert view={{ v }}></@insert>`. Only `</@insert>` is consumed after
  it; the parent's closing tag is left alone.
- This is how ui-kit passes content in: `CardProps.body`, `DialogTemplateProps.body`, `PageHeaderProps.actions`,
  `TabItem.panel`, `ShellProps.sidebar`, and so on.

---

## 7. Unnamed attribute expressions and `when(...)`

A bare `{{ expr }}` inside an opening tag becomes a call to `renderAttribute(os, _xmlStream, expr)`, which is defined in
`src/view.cxy`. What it writes depends on the type of `expr`:

| Type of `expr` | Written |
|----------------|---------|
| Optional `T?` | the value if present, otherwise nothing |
| Pointer | the target if not null |
| Struct with `const func name(os)` and `const func value(os)` | ` name="value"`. The name is filtered and the value is escaped. With a `!!` operator, nothing when it is false. |
| String (`String`, `strview`, `string`) | ` ` + one or more flag names (`"disabled"`, `"open hidden"`), filtered. Nothing when it is null or empty. |
| Other struct or class with `str(os)` | ` ` + its `str` output, **raw**. With `!!`, only when true. |
| 2-tuple `(name, value)` | ` name="value"`. The name is filtered and the value is escaped. |

"Filtered" means every byte that cannot be in an attribute name is dropped: whitespace (kept as a separator between flag
names), control characters, `"`, `'`, `<`, `>`, `/`, `=`, `&` and backtick (`isAttributeNameChar` in `src/view.cxy`). So
`"x onclick=\"alert(1)\""` becomes the harmless flags `x onclickalert(1)` and cannot add a valued attribute or close the tag.

`when(cond, value)` returns `value` as an optional when `cond` is true, and `null` when it is false. Together with the rules
above, that makes conditional attributes:

```cxy
<button ... {{ when(entry.0.disabled, "disabled") }}>
<div class="ui-popover-panel" popover="auto" {{ when(!!_props.id, ("id", &panelId)) }}>
<@record:ui-shell {{ HxClass("ui-shell", &_props.className) }} {{ when(_props.rail, ("data-collapse-mode", "icons")) }}>
```

`HxNotEmpty(name, &value)` from cxyml writes ` name="value"` only when the string is not empty. ui-kit adds
`HxClass`, `HxVariant` and others as name/value structs (`ui-kit/src/attrs.cxy`).

A string is only ever flag names, so `"data-active=\"true\""` is written as `data-activetrue`; use the tuple or name/value
form for an attribute with a value. A struct with only `str(os)` (ui-kit's `HxIconSize`, `HxLabel`) is the trusted path: its
output is written raw, so it must escape any data it writes.

---

## 8. Conditionals: `{{ if }}` / `{{ else if }}` / `{{ else }}` / `{{ /if }}`

```cxy
{{ if moreMode }}
    {{ if hasSummary }}<span class="ui-pagination-summary">{{ _props.summary }}</span>{{ /if }}
{{ else if prevSafe }}
    <a class="ui-pagination-link" href={{ _props.prevHref }}>Previous</a>
{{ else }}
    <span class="ui-pagination-link" aria-disabled="true">Previous</span>
{{ /if }}
```

- The condition is any Cxy expression. Branches nest, and may hold elements, text, loops and components.
- `if`, `else` and `for` are recognised only when followed by whitespace or `}`. `{{ if(x) }}` is read as an ordinary
  expression and fails.
- An empty condition is an error: `empty condition in '{{ if }}' / '{{ else if }}'`.
- Directives go between elements, not inside a tag. Inside a tag, use `when(...)`.

---

## 9. Loops: `{{ for x in xs }}` / `{{ /for }}`

```cxy
{{ for entry in _props.items }}
    <button class="ui-tabs-tab" data-tab={{ strOrDefault(&entry.0.id) }}>{{ strOrDefault(&entry.0.label) }}</button>
{{ /for }}
```

The plugin generates `for (var x in xs) { ... }`. With one loop variable, Cxy binds a **tuple**: `x.0` is the element and `x.1`
is the index. The templates in ui-kit and migent all use `entry.0`, `opt.0` and `line.0`.

- Only one name may come before `in`. `{{ for x, i in xs }}` is an error: `expected 'in' after loop variable`.
- The range is any Cxy expression, for example `{{ for url in table&.styles() }}`.

---

## 10. `<@action:tag>` and `<@record:tag>`

`<@id:tag attrs...>...</@id:tag>` writes a normal `<tag ...>...</tag>`, but first calls `dispatch(scope, this, "id", "tag")`
(through the `cxymlDispatch` macro).

- `dispatch` asks `this.action("id", "tag")`, then the view of each frame going up the scope, until one returns true.
- `action(id, tag): bool` returns true when it handled the action (dispatch stops), false to pass it up. The default
  returns false. Any ancestor can handle an action: a layout, a form, the root.
- The closing tag can be `</@id:tag>` or `</tag>`.
- This works on components too.

ui-kit uses the id `record`:

```cxy
<@record:ui-pagination target={{ _props.target }} {{ HxMode(&_props.mode) }}><PaginationNav props={{ &_props }} /></@record:ui-pagination>
```

The action goes up the scope to the response's `SsrRoot`, which handles `record`: it stores the tag in a set, and the page then loads that custom element's JS module. Any component that renders a ui-kit custom
element (`ui-tabs`, `ui-popover`, ...) must use `<@record:...>`. Otherwise its script is not loaded.

---

## 11. The View model

All of these live in `src/view.cxy`.

- **`ViewBase`**
  - Has an attribute map, the `virtual action(id, tag): bool` hook and the abstract
    `virtual render(os: &OutputStream, scope: &const RenderScope? = null)`. It keeps no parent.
- **`RenderScope`** (a `@scoped` struct, made on the stack)
  - `view` (the view that made the frame), `up` (the frame above, or null) and `root` (the outermost view, fixed when the
    frame is made: `up ? up.root : view`); `parent()` is `up`'s view.
  - Inside `render(os, scope)`: `scope.view` is the parent, `scope.root` the root, `scope.parent()` the parent's parent.
    `scope` is null when the view is rendered on its own; then there are no ancestors and an action reaches only the view.
  - The same view inserted in two places gets a different chain in each.
  - A hand-written render of a child passes a frame along: `var frame = RenderScope(this, scope); child.render(os, &frame)`.
- **`dispatch(scope, origin, id, tag): bool`** offers an action to `origin`, then up the scope.
- **`View: ViewBase`**
  - Adds children (`addChild`, `removeChild`, `clearChildren`) and a `_tag`.
  - Its default `render` writes `<tag attrs>children</tag>`, each child in a frame for the View; a void tag writes `<tag attrs />`; a view with no tag writes only
    its children.
  - Attribute names are filtered, values escaped, and a URL attribute (`href`, `src`, ...) with an unsafe value
    (`javascript:`, `data:`, ...) is left out (`renderAttributes`).
  - Components override `render` with a `cxyml::render(...)`.
- **Built-in classes** (`src/elements.cxy`): `Text`, `Button`, `Input`, `Label`, `Span`, `P`, `H1`–`H3`, `A`, `Img` and `Div`.
  They build HTML in code. `Text` escapes its content; the rest escape through `View.render`.

### SsrPageComponent (ui-kit)

`ui-kit/src/ssr-component.cxy` adds the response model.

- **The root.** For each request, `Ssr` creates an `SsrRoot` and renders the page (or layout) into the response body with a
  frame for it: `var frame = RenderScope(&root); page.render(os, &frame)`.
- **The chain.** Because every component and inserted view renders in a frame for its parent, each nested
  `SsrPageComponent` reaches the root as `scope.root`.
- **What it reaches.** Through the scope it reaches:
  - `record` actions, which `SsrRoot` handles by recording the tag;
  - `moduleTable(scope)`;
  - `recorded(scope)`.
- **Without a root** (a component rendered alone, as in a test), nothing is recorded.

A page in migent, shortened:

```cxy
@page("/")
pub class InboxPage: SsrPageComponent {
    type Props = InboxPageProps
    _props: InboxPageProps

    func `init`(props: InboxPageProps) { _props = &&props }

    @override
    func render(os: &OutputStream, scope: &const RenderScope? = null): void {
        var header = PageHeaderProps{ title: "Inbox".S, subtitle: "What needs you, across every project.".S, actions: AddProjectButton() }
        cxyml::render("""
            <@record:migent-projects>
                <div class="ui-stack">
                    <PageHeader props={{ header }} />
                    <NeedsRegion props={{ _props }} />
                </div>
            </@record:migent-projects>
        """)
    }
}
```

Locals that a template uses must be declared before the `cxyml::render` call. The template is expanded in place, in the same
scope.

---

## 12. Errors

The plugin reports markup errors at the template's location and stops at the first one, for example:

- `mismatched closing tag: expected '</div>' but found '</span>'`
- `<div> is not closed; expected '</div>'`
- `closing tag has no matching opening tag`
- `'{{ if }}' is not closed: expected '{{ /if }}' before a closing tag` (or `before the end of the markup`)
- `'{{ if }}' cannot be used inside a tag; for a conditional attribute write {{ when(cond, "name") }}`
- `'{{ else }}' without a matching opening directive`
- `unterminated template directive '{{ ... }}'`
- `expected a quoted string or '{{ expr }}' as the value of 'a'`, for `a=b` with no quotes
- `<Card> is a component and its children would not be rendered; ...`
- `'onclick' cannot take a dynamic value: ...`
- `<@insert> takes only one attribute, 'view={{ expr }}'`
- `unexpected character inside tag`

Other mismatches read `expected X but found Y`, with the tokens named. Errors inside an expression are reported by the Cxy
compiler.
