# cxyml

A compile-time server-side rendering (SSR) library for Cxy. Write HTML components using familiar XML-like markup in `.cxyml` files or inline strings — the compiler transforms them into direct stream writes at build time. Zero runtime parsing, zero allocations per render.

## How It Works

Components are plain Cxy classes that extend `View` and implement a `render` method. The `cxyml` compiler plugin processes your markup at compile time and generates efficient code that writes HTML directly to an `OutputStream`.

```cxy
import plugin "cxyml" as cxyml
import { View, RenderScope } from "@cxyml"

pub class Greeting: View {
    - _name:    String;
    - _message: String;

    func `init`(name: String, message: String) {
        _name    = &&name
        _message = &&message
    }

    @override
    func render(os: &OutputStream, scope: &const RenderScope? = null): void {
        cxyml::render("""
            <div class="card">
                <h1>Hello, {{ _name }}!</h1>
                <p>{{ _message }}</p>
            </div>
        """)
    }
}

func main(): i32 {
    var card = Greeting("Alice".S, "Welcome to cxyml.".S)
    card.render(&stdout)
    return 0
}
```

Output (static whitespace is folded, so the markup comes out on one line):

```html
<div class="card"><h1>Hello, Alice!</h1><p>Welcome to cxyml.</p></div>
```

## Installation

Add `cxyml` to your `Cxyfile.yaml`:

```yaml
dependencies:
  - name: cxyml
    repository: https://github.com/cxy-lang/cxyml.git
    version: "*"
    tag: v0.1.0
```

Then import it in your source file:

```cxy
import plugin "cxyml" as cxyml
import { View, ViewBase, RenderScope, htmlEscape } from "@cxyml"
```

## Calling `cxyml::render`

| Form | Writes to |
|------|-----------|
| `cxyml::render("markup")` | `os`, the `render(os, scope)` parameter in scope |
| `cxyml::render("file.cxyml")` | `os`; the file is read at compile time, relative to the calling source file |
| `cxyml::render(stream, "markup")` | `stream`, which must be a plain variable or path (it is repeated in every write) |
| `cxyml::render(stream, sc, "markup")` | `stream`, passing the render scope `sc` (a plain variable or path) instead of `scope` |

Components, `<@insert>` and `<@id:tag>` refer to the render scope by the name `scope`, as every write refers to `os`, so
a template using them must sit inside `render(os, scope)` (or name both). Overrides repeat the default:
`func render(os: &OutputStream, scope: &const RenderScope? = null): void`.

A string counts as a file path only when it ends in `.cxyml` and has no `<`, `{` or line break in it.

## Markup Syntax

### Interpolation

Use `{{ expr }}` to embed any Cxy expression. Values written into text or an attribute value are HTML-escaped
(`& < > " '`).

```cxyml
<p>{{ _title }}</p>
<span class="{{ _cssClass }}">{{ _count }}</span>
```

Braces and `}}` inside string literals in the expression are fine: `{{ x == "}}" ? "a" : "b" }}`.

HTML escaping is right for text and quoted attribute values only. It does **not** make a value safe in:

- a URL attribute (`href`, `src`, `action`, ...): `javascript:` URLs pass. Check URLs yourself (ui-kit has `isSafeUrl`;
  cxyml's `isSafeUrl(strview)` is used by the built-in element classes);
- an `on*` event handler: the browser decodes the entities before running it, so cxyml refuses `onclick={{ x }}` (and
  `{{ }}` inside a quoted `on*` value) at compile time;
- `<script>` and `<style>`: their content is raw text, so `{{ }}` is not expanded there (see below).

### Conditionals

```cxyml
{{ if _isLoggedIn }}
    <a href="/logout">Sign out</a>
{{ /if }}
```

`{{ else if cond }}` and `{{ else }}` are also supported:

```cxyml
{{ if _posts.empty() }}
    <div class="empty-state">
        <p>No posts yet. Check back soon!</p>
    </div>
{{ else if _posts.size() == 1 }}
    <p>One post.</p>
{{ else }}
    <div class="post-grid">
        {{ for post in _posts }}
            <PostCard post={{ @copy post.0 }} />
        {{ /for }}
    </div>
{{ /if }}
```

Directives belong in content, not inside a tag; `<div {{ if x }}hidden{{ /if }}>` is a compile error. Use an unnamed
attribute instead: `<div {{ when(x, "hidden") }}>`.

### Loops

Use `{{ for x in collection }}` / `{{ /for }}` to iterate over any enumerable value. The loop variable is a tuple where `.0` is the element and `.1` is the index (matching Cxy's standard `for` semantics).

```cxyml
{{ for post in _posts }}
    <PostCard post={{ @copy post.0 }} />
{{ /for }}
```

### Attribute Values

| Form | Written as |
|------|------------|
| `name="text"` | as written; a `"` inside (from `'...'` quoting) becomes `&quot;` |
| `name="a {{ expr }} b"` | the text, with each `{{ expr }}` escaped |
| `name={{ expr }}` | `name="..."`, the value escaped |
| `name` | a flag attribute |
| `{{ expr }}` (no name) | an unnamed attribute expression, see below |

```cxyml
<a href={{ f"/post/{_post.slug}" }} class="link {{ _extra }}">Read more</a>
<input type="text" name="title" required />
```

### Unnamed attribute expressions and `when`

`<div {{ expr }}>` writes attributes computed at run time (`renderAttribute` in src/view.cxy):

| Value | Written |
|-------|---------|
| null optional or pointer | nothing |
| a string | one or more flag names (`"disabled"`, `"open hidden"`); characters not valid in a name are dropped |
| a `(name, value)` tuple | `name="value"`, name filtered, value escaped |
| a struct/class with `name(os)` and `value(os)` | `name="value"`, name filtered, value escaped; skipped when its `!!` is false |
| any other struct/class with `str(os)` | its `str` output, **raw**: such a writer must escape data itself |

`when(cond, value)` gives `value` or null:

```cxyml
<details {{ when(_open, "open") }} {{ when(!!_id, ("id", &_id)) }}>...</details>
```

### Void and self-closing tags

Void elements (`area base br col embed hr img input link meta param source track wbr`) never have children and are
written as `<tag ... />`, with or without `/` in the markup. Any other element written `<div />` gets a real closing
tag: `<div></div>`.

```cxyml
<meta charset="UTF-8">
<link rel="stylesheet" href="/style.css" />
<input type="email" name="email" required>
<Navbar brand="DevBlog" />
```

### Whitespace

Static text is folded: each run of whitespace becomes one space, and indentation at the start or end of an element is
dropped. A space is kept between inline items on the same line, including before a directive
(`Spent {{ if x }}$5{{ /if }}` renders `Spent $5`). Inside `<pre>` and `<textarea>` static text is kept exactly.

### HTML Entities

Standard HTML entities pass through untouched:

```cxyml
<p>By {{ _author }} &middot; {{ _date }}</p>
<a href="/">&larr; Back to posts</a>
<title>{{ _title }} &mdash; DevBlog</title>
```

### Script and Style Blocks

`<script>` and `<style>` content is raw text: it is copied as written up to the closing tag, with no tags,
interpolation, escaping or whitespace folding inside.

```cxyml
<script>
    if (a < b) { document.body.dataset.ready = "{{ not interpolated }}"; }
</script>
```

### Errors

Broken markup is a compile error: an unclosed element (`<div>hi`), a mismatched or stray closing tag, a directive
left open (`'{{ if }}' is not closed: expected '{{ /if }}' before a closing tag`), and the component cases below.

### External Template Files

Put your markup in a `.cxyml` file and reference it by path. The file is resolved at compile time — no runtime file I/O.
Within one compiler run each file is read and parsed once.

```cxy
@override
func render(os: &OutputStream, scope: &const RenderScope? = null): void {
    cxyml::render("greeting.cxyml")
}
```

`greeting.cxyml`:

```html
<div class="greeting-card">
    <h1>Hello, {{ _name }}!</h1>
    <p class="greeting-message">{{ _message }}</p>
    {{ if _showFooter }}
    <footer>
        <small>Rendered with cxyml</small>
    </footer>
    {{ /if }}
</div>
```

### Components

Use other `View` subclasses as tags directly in your markup. Uppercase tags are treated as components: the tag becomes
a constructor call, then `render(os, &frame)` with a `RenderScope` frame for `this` (see below).

```cxyml
<div class="layout">
    <Navbar brand={{ _brand }} />
    <section class="content">
        <PostCard title="Getting Started" href="/posts/getting-started" />
    </section>
    <Footer copyright={{ _year }} />
</div>
```

**Attributes are positional constructor arguments, in the order written; their names are ignored.**
`<Icon name="menu" size={{16}} />` becomes `Icon("menu", 16)`, so reordering the attributes changes which parameter gets
which value. ui-kit components take a single `props={{ ... }}` argument for this reason.

A component cannot take children, flag attributes, unnamed `{{ }}` attributes, or `{{ }}` inside a quoted value: each is
a compile error rather than being dropped. Pass content as a prop and write it with `<@insert>`.

### Inserting a view: `<@insert>`

`<@insert view={{ expr }} />` renders an existing view in place, with a frame for `this`, like a component. `expr` may be
a view, a `&View` or a `&const View` (a view borrowed from props it doesn't own); views are shared handles, so nothing is
copied. `view` is its only attribute. It may be written `<@insert view={{ v }}>` or `<@insert view={{ v }}></@insert>`.

### The render scope

A view keeps no parent: where it is rendered is the render's business. Each component and `<@insert>` gets a
`RenderScope` frame made on the stack for the view whose template has it:

```cxy
pub struct RenderScope {
    view: &ViewBase                 // the view that rendered this one: its parent
    up: &const RenderScope?         // the frame above (null at the top)
    root: &ViewBase                 // the outermost view of the chain
    const func parent(): &ViewBase? // up's view: the parent's parent
}
```

Inside `render(os, scope)`, `scope.view` is the parent and `scope.root` the root; `scope` is null when the view is
rendered on its own (`view.render(&out)`, `renderToString()`). The same view inserted in two places sees a different
parent in each. A hand-written render passes a frame along: `var frame = RenderScope(this, scope); child.render(os, &frame)`.

### Action hooks: `<@id:tag>`

`<@record:div class="x">...</div>` calls `dispatch(scope, this, "record", "div")` and then writes
`<div class="x">...</div>`. `dispatch` offers the action to `this`, then to each view up the scope, until one's
`action(id, tag): bool` returns true (handled). `ViewBase.action` returns false, passing it up.

## Built-in Elements

cxyml ships a set of ready-to-use element classes for building UI programmatically when you prefer code over markup:

| Class | HTML tag | Notes |
|-------|----------|-------|
| `Text` | _(none)_ | Text node, HTML-escaped |
| `Div` | `<div>` | Block container |
| `Span` | `<span>` | Inline container |
| `P` | `<p>` | Paragraph |
| `H1` `H2` `H3` | `<h1>` `<h2>` `<h3>` | Headings |
| `A` | `<a>` | Link — takes `href` and text |
| `Button` | `<button>` | Button with optional label |
| `Input` | `<input>` | Void, takes `type` |
| `Label` | `<label>` | Form label |
| `Img` | `<img>` | Void, takes `src` and `alt` |

All elements extend `View` and support `setAttribute`, `addClass`, `setId`, `addChild`, and `render`. Rendering escapes
text and attribute values, drops characters that are not valid in an attribute name, and leaves out a URL attribute
(`href`, `src`, ...) whose value is not `http(s)`, `mailto`, `tel` or scheme-less.

```cxy
import { Div, H1, P, A } from "@cxyml"

var container = Div()
container.setId("main".S)
container.addClass("wrapper".S)
container.addChild(H1("Welcome".S))
container.addChild(P("Get started below.".S))
container.addChild(A("/docs".S, "Read the docs".S))

container.render(&stdout)
```

## API Reference

### `ViewBase`

Base class for all renderable components.

| Method | Description |
|--------|-------------|
| `setAttribute(key, value)` | Set an HTML attribute |
| `getAttribute(key)` | Get an attribute value |
| `removeAttribute(key)` | Remove an attribute |
| `setClass(name)` | Set the `class` attribute |
| `addClass(name)` | Append a class name |
| `setId(id)` | Set the `id` attribute |
| `action(id, tag): bool` | Hook for `<@id:tag>` markup; true = handled, false = pass it up |
| `render(os, scope = null)` | Write HTML to an `OutputStream`, inside the render scope `scope` |

### `RenderScope` and `dispatch`

| Item | Description |
|------|-------------|
| `RenderScope(view, up = null)` | A frame for `view` under `up`; `root` is `up.root`, or `view` without `up` |
| `scope.view` / `scope.root` / `scope.parent()` | The parent, the root, the parent's parent |
| `dispatch(scope, origin, id, tag): bool` | Offers an action to `origin`, then up the scope; true when handled |

### `View`

Extends `ViewBase` with child management and tag-based rendering.

| Method | Description |
|--------|-------------|
| `addChild(child)` | Add a child element |
| `removeChild(index)` | Remove child at index |
| `clearChildren()` | Remove all children |
| `childrenCount()` | Number of direct children |
| `renderToString()` | Render to a `String` instead of a stream |

### `htmlEscape`

Writes a value HTML-escaped to a stream. The plugin itself escapes through `CxymlOutputStream` (the `_xmlStream` it
declares in each render); `htmlEscape` is for your own rendering code, such as a `str(os)` attribute writer.

```cxy
import { htmlEscape } from "@cxyml"

htmlEscape(&stdout, userInput)
```

## Testing

```bash
cxy package run run-tests   # plugin unit tests (lexer, parser, codegen) in C
cxy package install         # rebuilds the plugin after changing src/plugin
cxy package test            # runtime tests and end-to-end render tests (tests/render)
```

See docs/GUIDE.md for a task-oriented guide.
