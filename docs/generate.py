#!/usr/bin/env python3
"""Builds the qiq manual (docs/html/) from docs/src/.

    python3 docs/generate.py           # write docs/html/
    python3 docs/generate.py --check   # also compile and run every example that
                                       # shows its output, and compare (needs a
                                       # built ./target/release/qiq)

Sources:
  src/language/*.html  language pages: an HTML fragment whose first line is
                       `<!-- title: ... -->`. Code goes in fenced blocks:
                       ```qiq (or ```sh) ... ```, optionally followed by an
                       ```output block with what the program prints.
  src/stdlib.py        the standard library reference: categories, functions,
                       and exception classes.

No dependencies beyond Python 3.
"""

import html
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from std_imports import add_imports, import_lines, module_of, used  # noqa: E402

ROOT = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(ROOT, "src")
OUT = os.path.join(ROOT, "html")
QIQ = os.path.join(ROOT, "..", "target", "release", "qiq")

sys.path.insert(0, SRC)
import stdlib  # noqa: E402

# Language pages, in menu order: (section, file slug, menu label).
LANGUAGE = [
    ("Getting started", "introduction", "Introduction"),
    ("Getting started", "installation", "Installing and running"),
    ("Language reference", "basic-syntax", "Basic syntax"),
    ("Language reference", "types", "Types"),
    ("Language reference", "variables", "Variables"),
    ("Language reference", "operators", "Operators"),
    ("Language reference", "control-structures", "Control structures"),
    ("Language reference", "functions", "Functions"),
    ("Language reference", "anonymous-functions", "Anonymous functions"),
    ("Language reference", "strings", "Strings and chars"),
    ("Language reference", "arrays", "Arrays"),
    ("Language reference", "maps", "Maps"),
    ("Language reference", "tuples", "Tuples"),
    ("Language reference", "classes", "Classes and objects"),
    ("Language reference", "static", "Static members"),
    ("Language reference", "structs", "Structs"),
    ("Language reference", "interfaces", "Interfaces"),
    ("Language reference", "enums", "Enums"),
    ("Language reference", "generics", "Generics"),
    ("Language reference", "exceptions", "Exceptions"),
    ("Language reference", "tasks", "Tasks and concurrency"),
    ("Language reference", "modules", "Modules"),
    ("Language reference", "packages", "Packages"),
    ("Language reference", "testing", "Testing"),
    ("Language reference", "memory", "Memory management"),
    ("Language reference", "printing", "Printing"),
]

# ---------------------------------------------------------------------------
# Syntax highlighting
# ---------------------------------------------------------------------------

KEYWORDS = set(
    "function return try catch finally throw if else new foreach while switch case default as "
    "break continue class abstract final static public private protected extends interface "
    "implements parent print println import from extern self this enum struct".split()
)
TYPES = set("int double bool string char byte void map".split())
LITERALS = set("true false null".split())
TOKEN = re.compile(
    r"(?P<comment>//[^\n]*|/\*.*?(?:\*/|$))"
    r"|(?P<string>\"(?:\\.|[^\"\\])*\")"
    r"|(?P<raw>`[^`]*`?)"
    r"|(?P<fstring>f\"(?:\\.|[^\"\\])*\")"
    r"|(?P<char>'(?:\\.|[^'\\])')"
    r"|(?P<number>\b\d+(?:\.\d+)?(?:[eE][+-]?\d+)?\b)"
    r"|(?P<word>[A-Za-z_][A-Za-z0-9_]*)"
    r"|(?P<other>.)",
    re.S,
)


def highlight_qiq(code):
    out = []
    for match in TOKEN.finditer(code):
        kind = match.lastgroup
        text = html.escape(match.group())
        if kind == "word":
            word = match.group()
            if word in KEYWORDS:
                kind = "kw"
            elif word in TYPES:
                kind = "type"
            elif word in LITERALS:
                kind = "lit"
            elif word[0].isupper():
                kind = "cls"
            elif code[match.end():match.end() + 1] == "(":
                kind = "fn"
            else:
                out.append(text)
                continue
        elif kind in ("raw", "fstring"):
            kind = "string"
        elif kind == "other":
            out.append(text)
            continue
        out.append(f'<span class="{kind}">{text}</span>')
    return "".join(out)


def highlight_sh(code):
    lines = []
    for line in code.split("\n"):
        if "#" in line:
            command, comment = line.split("#", 1)
            lines.append(f'{html.escape(command)}<span class="comment">#{html.escape(comment)}</span>')
        else:
            lines.append(html.escape(line))
    return "\n".join(lines)


def code_block(language, code, label=None):
    body = highlight_qiq(code) if language == "qiq" else highlight_sh(code) if language == "sh" else html.escape(code)
    caption = f'<div class="code-label">{html.escape(label)}</div>' if label else ""
    return f'<div class="code {language}">{caption}<pre><code>{body}</code></pre></div>'


def output_block(text):
    return (
        '<div class="output"><div class="output-label">Output</div>'
        f"<pre>{html.escape(text)}</pre></div>"
    )


FENCE = re.compile(r"```(qiq|sh|output|text)\n(.*?)\n```(?:\n+```output\n(.*?)\n```)?", re.S)


def render_fences(fragment, examples, page):
    """Replaces fenced blocks with highlighted HTML; collects runnable examples."""

    def replace(match):
        language, code, output = match.group(1), match.group(2), match.group(3)
        if language == "qiq":
            code = add_imports(code)
        if language == "qiq" and output is not None:
            examples.append((page, code, output))
        rendered = code_block(language, code)
        if output is not None:
            rendered += output_block(output)
        return rendered

    return FENCE.sub(replace, fragment)


# ---------------------------------------------------------------------------
# Pages
# ---------------------------------------------------------------------------


def slug_of_function(name):
    return f"function.{name.replace('_', '-')}.html"


def category_page(category):
    return f"ref.{category['slug']}.html"


# ---------------------------------------------------------------------------
# The standard library's structure: globals and modules
# ---------------------------------------------------------------------------
#
# Functions and classes that need no import are "globals"; everything else
# belongs to the module it's imported from (std_imports.module_of), and
# modules nest by their paths: std/net/http/server is inside std/net/http,
# which is inside std/net. A module's page is its category's page when it
# has one (so links to ref.*.html keep working), or a page made for it from
# stdlib.MODULE_PAGES.

CLASS_TITLE = re.compile(r"The (.+?) (?:class|classes|interface|interfaces)$")


def class_page_names(title):
    """The classes a class page is about: ["Task", "Job"] for "The Task and
    Job classes"; none for "Exception classes"."""
    match = CLASS_TITLE.fullmatch(title)
    return match.group(1).split(" and ") if match else []


def class_page_module(title):
    names = class_page_names(title)
    return module_of(names[0]) if names else None


class Module:
    def __init__(self, path):
        self.path = path
        self.category = None
        self.functions = []      # (function, category) pairs
        self.classes = []        # CLASS_PAGES entries
        self.children = []
        self.parent = None

    @property
    def title(self):
        if self.category is not None:
            return self.category["title"]
        return stdlib.MODULE_PAGES[self.path][0]

    @property
    def intro(self):
        if self.category is not None:
            return self.category["intro"]
        return stdlib.MODULE_PAGES[self.path][1]

    @property
    def href(self):
        if self.category is not None:
            return category_page(self.category)
        return "module." + self.path[len("std/"):].replace("/", ".") + ".html"

    def ancestors(self):
        """This module and those it's inside, outermost first."""
        chain = []
        module = self
        while module is not None:
            chain.insert(0, module)
            module = module.parent
        return chain


def library_structure():
    """(global categories, global class pages, modules by path, top-level
    modules). A global category lists only its global functions."""
    modules = {}

    def module(path):
        if path not in modules:
            modules[path] = Module(path)
        return modules[path]

    global_categories = []
    for category in stdlib.CATEGORIES:
        paths = {module_of(f["name"]) for f in category["functions"]}
        imported = [f for f in category["functions"] if module_of(f["name"]) is not None]
        if len(paths) == 1 and None not in paths:
            owner = module(paths.pop())
            owner.category = category
            owner.functions.extend((f, category) for f in category["functions"])
            continue
        # Global, apart from any imported functions, which go to their modules.
        global_functions = [f for f in category["functions"] if module_of(f["name"]) is None]
        global_categories.append(dict(category, functions=global_functions))
        for function in imported:
            module(module_of(function["name"])).functions.append((function, category))
    global_classes = []
    for entry in stdlib.CLASS_PAGES:
        path = class_page_module(entry[1])
        if path is None:
            global_classes.append(entry)
        else:
            module(path).classes.append(entry)
    for path, owner in modules.items():
        if owner.category is None and path not in stdlib.MODULE_PAGES:
            raise SystemExit(f"{path} has no category, so it needs an entry in stdlib.MODULE_PAGES")
    # Nesting: each module inside the longest other module path it starts with.
    for path, owner in modules.items():
        parents = [other for other in modules if path.startswith(other + "/")]
        if parents:
            owner.parent = modules[max(parents, key=len)]
            owner.parent.children.append(owner)
    for owner in modules.values():
        owner.children.sort(key=lambda child: child.path)
    top = sorted((m for m in modules.values() if m.parent is None), key=lambda m: m.path)
    return global_categories, global_classes, modules, top


GLOBAL_CATEGORIES, GLOBAL_CLASSES, MODULES, TOP_MODULES = library_structure()


def module_in_order(top=TOP_MODULES):
    """Every module, depth first, in menu order."""
    for module in top:
        yield module
        yield from module_in_order(module.children)


def home_of(href):
    """Where a page belongs: ("global", category or class page entry, None)
    or ("module", module, function or None), or None for other pages."""
    for category in GLOBAL_CATEGORIES:
        if href == category_page(category) or any(href == slug_of_function(f["name"]) for f in category["functions"]):
            return ("global", category)
    for entry in GLOBAL_CLASSES:
        if href == entry[0]:
            return ("global", entry)
    for module in MODULES.values():
        if href == module.href or any(href == slug_of_function(f["name"]) for f, _ in module.functions) \
                or any(href == entry[0] for entry in module.classes):
            return ("module", module)
    return None


def nav_link(href, label, current, code=False):
    cls = ' class="active"' if href == current else ""
    text = f"<code>{html.escape(label)}</code>" if code else html.escape(label)
    return f'<a href="{href}"{cls}>{text}</a>'


def render_module_nav(module, current, home):
    """A module in the menu: its path, and, if the current page is in it, its
    classes, its functions (on its own pages), and its submodules."""
    parts = [f"<li>{nav_link(module.href, module.path, current, code=True)}"]
    open_here = home is not None and home[0] == "module" and module in home[1].ancestors()
    if open_here:
        parts.append('<ul class="children">')
        for href, title, _, _ in module.classes:
            parts.append(f"<li>{nav_link(href, class_label(title), current)}</li>")
        if home[1] is module:
            for function, _ in module.functions:
                href = slug_of_function(function["name"])
                parts.append(f"<li>{nav_link(href, function['name'], current, code=True)}</li>")
        for child in module.children:
            parts.append(render_module_nav(child, current, home))
        parts.append("</ul>")
    parts.append("</li>")
    return "".join(parts)


def class_label(title):
    """A class page's menu label: "Task and Job" for "The Task and Job
    classes", the title for others."""
    names = class_page_names(title)
    return " and ".join(names) if names else title


def render_nav(current):
    home = home_of(current)
    parts = []
    section = None
    for entry_section, slug, label in LANGUAGE:
        if entry_section != section:
            if section is not None:
                parts.append("</ul>")
            section = entry_section
            parts.append(f"<h2>{html.escape(section)}</h2><ul>")
        parts.append(f"<li>{nav_link(slug + '.html', label, current)}</li>")
    parts.append("</ul>")
    parts.append('<h2>Globals</h2><ul>')
    parts.append(f"<li>{nav_link('globals.html', 'Overview', current)}</li>")
    for category in GLOBAL_CATEGORIES:
        href = category_page(category)
        parts.append(f"<li>{nav_link(href, category['title'], current)}")
        if home is not None and home[0] == "global" and home[1] is category:
            parts.append('<ul class="children">')
            for function in category["functions"]:
                parts.append(f"<li>{nav_link(slug_of_function(function['name']), function['name'], current, code=True)}</li>")
            parts.append("</ul>")
        parts.append("</li>")
    for href, title, _, _ in GLOBAL_CLASSES:
        parts.append(f"<li>{nav_link(href, class_label(title) if class_page_names(title) else title, current)}</li>")
    parts.append("</ul>")
    parts.append('<h2>Standard library</h2><ul class="modules">')
    parts.append(f"<li>{nav_link('stdlib.html', 'Overview', current)}</li>")
    for module in TOP_MODULES:
        parts.append(render_module_nav(module, current, home))
    parts.append("</ul>")
    return "\n".join(parts)


def page_order():
    """Every page in reading order, for previous/next links: the language
    pages, the globals, then each module's page, functions, classes, and
    submodules."""
    order = [(f"{slug}.html", label) for _, slug, label in LANGUAGE]
    order.append(("globals.html", "Globals"))
    for category in GLOBAL_CATEGORIES:
        order.append((category_page(category), category["title"]))
        order.extend((slug_of_function(f["name"]), f["name"]) for f in category["functions"])
    order.extend((href, title) for href, title, _, _ in GLOBAL_CLASSES)
    order.append(("stdlib.html", "Standard library"))
    for module in module_in_order():
        order.append((module.href, module.path))
        order.extend((slug_of_function(f["name"]), f["name"]) for f, _ in module.functions)
        order.extend((href, title) for href, title, _, _ in module.classes)
    return order


def breadcrumbs_for(href):
    """The trail to a standard library page, not counting the page itself."""
    home = home_of(href)
    if home is None:
        return [("introduction.html", "Manual")]
    if home[0] == "global":
        trail = [("globals.html", "Globals")]
        if isinstance(home[1], dict) and href != category_page(home[1]):
            trail.append((category_page(home[1]), home[1]["title"]))
        return trail
    trail = [("stdlib.html", "Standard library")]
    for module in home[1].ancestors():
        if module.href != href:
            trail.append((module.href, module.path))
    return trail


def module_tree(module):
    """A module's classes and submodules, as a nested list, with each
    submodule's classes and submodules in turn."""
    items = []
    for href, title, summary, _ in module.classes:
        kind = "interface" if title.endswith(("interface", "interfaces")) else "class"
        items.append(f'<li class="{kind}"><a href="{href}">{html.escape(class_label(title))}</a> — {summary}</li>')
    for child in module.children:
        items.append(
            f'<li class="module"><a href="{child.href}"><code>{child.path}</code></a> — {child.title}'
            + module_tree(child) + "</li>"
        )
    return f'<ul class="module-tree">{"".join(items)}</ul>' if items else ""


def function_listing(functions):
    rows = "".join(
        f'<tr><td><a href="{slug_of_function(f["name"])}"><code>{f["name"]}</code></a></td><td>{f["purpose"]}</td></tr>'
        for f in functions
    )
    return f'<table class="listing"><thead><tr><th>Function</th><th>Description</th></tr></thead><tbody>{rows}</tbody></table>'


def layout(href, title, body, breadcrumbs):
    order = page_order()
    index = next((i for i, (h, _) in enumerate(order) if h == href), None)
    pager = ""
    if index is not None:
        previous = order[index - 1] if index > 0 else None
        following = order[index + 1] if index + 1 < len(order) else None
        pager = '<nav class="pager">'
        pager += f'<a class="prev" href="{previous[0]}">« {html.escape(previous[1])}</a>' if previous else "<span></span>"
        pager += f'<a class="next" href="{following[0]}">{html.escape(following[1])} »</a>' if following else "<span></span>"
        pager += "</nav>"
    crumbs = " › ".join(
        [f'<a href="{h}">{html.escape(t)}</a>' for h, t in breadcrumbs] + [f"<span>{html.escape(title)}</span>"]
    )
    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(title)} - qiq Manual</title>
<link rel="stylesheet" href="style.css">
</head>
<body>
<header class="topbar">
  <button class="menu-toggle" aria-label="Show menu" onclick="document.body.classList.toggle('menu-open')">☰</button>
  <a class="brand" href="introduction.html"><span class="logo">qiq</span><span class="brand-text">Manual</span></a>
  <div class="search">
    <input id="search" type="search" placeholder="Search the manual" autocomplete="off" aria-label="Search the manual">
    <ul id="search-results" hidden></ul>
  </div>
</header>
<div class="layout">
<nav class="sidebar" aria-label="Manual">
{render_nav(href)}
</nav>
<main class="content">
<div class="breadcrumbs">{crumbs}</div>
{body}
{pager}
</main>
</div>
<script src="search.js"></script>
</body>
</html>
"""


def write(name, text):
    with open(os.path.join(OUT, name), "w", encoding="utf-8") as file:
        file.write(text)


def read_language_page(slug):
    with open(os.path.join(SRC, "language", f"{slug}.html"), encoding="utf-8") as file:
        text = file.read()
    match = re.match(r"<!-- title: (.*?) -->\n", text)
    if not match:
        raise SystemExit(f"src/language/{slug}.html must start with <!-- title: ... -->")
    return match.group(1), text[match.end():]


def signature_html(function):
    params = []
    for param in function["params"]:
        default = f' = <span class="default">{html.escape(param["default"])}</span>' if param.get("default") else ""
        # `string ...parts`: any number of strings.
        spread = "..." if param.get("variadic") else ""
        params.append(
            f'<span class="type">{html.escape(param["type"])}</span> {spread}<span class="param">{html.escape(param["name"])}</span>{default}'
        )
    return (
        f'<div class="synopsis"><code><span class="fn">{function["name"]}</span>('
        + ", ".join(params)
        + f'): <span class="type">{html.escape(function["returns"])}</span></code></div>'
    )


PRE_CODE = re.compile(r'<pre class="code">(.*?)</pre>', re.S)


def add_imports_html(fragment):
    """Adds the standard library imports that hand-written <pre class="code">
    examples need, so they're complete programs like the generated ones."""

    def replace(match):
        text = html.unescape(re.sub(r"<[^>]+>", "", match.group(1)))
        lines = import_lines(used(text))
        if not lines:
            return match.group(0)
        imports = "".join(highlight_qiq(line) + "\n" for line in lines)
        return f'<pre class="code">{imports}\n{match.group(1)}</pre>'

    return PRE_CODE.sub(replace, fragment)


def class_import_html(title):
    """The import line for a class page titled "The File class", or "The
    Task and Job classes"."""
    names = class_page_names(title)
    if not names or module_of(names[0]) is None:
        return ""
    return f'<p class="import">Import {"it" if len(names) == 1 else "them"} with <code>import {", ".join(names)} from "{module_of(names[0])}";</code></p>'


def import_html(name):
    """How to import a standard library name, or nothing for the prelude."""
    module = module_of(name)
    if module is None:
        return ""
    return f'<p class="import">Import it with <code>import {name} from "{module}";</code></p>'


def see_also_href(name):
    """A function's page, or the page of a class it names."""
    for href, title, _, _ in stdlib.CLASS_PAGES:
        if name in class_page_names(title):
            return href
    return slug_of_function(name)


def function_page(category, function, examples):
    href = slug_of_function(function["name"])
    parts = [
        f'<h1 class="refname"><code>{function["name"]}</code></h1>',
        f'<p class="refpurpose"><code>{function["name"]}</code> — {function["purpose"]}</p>',
        "<h2>Description</h2>",
        signature_html(function),
        import_html(function["name"]),
        f'<p>{function["description"]}</p>',
        "<h2>Parameters</h2>",
    ]
    if function["params"]:
        parts.append('<dl class="parameters">')
        for param in function["params"]:
            parts.append(f'<dt><code>{html.escape(param["name"])}</code></dt><dd>{param["description"]}</dd>')
        parts.append("</dl>")
    else:
        parts.append("<p>This function has no parameters.</p>")
    parts.append(f'<h2>Return values</h2><p>{function["return_description"]}</p>')
    if function.get("errors"):
        parts.append("<h2>Errors/Exceptions</h2><ul>")
        parts.extend(f"<li>{error}</li>" for error in function["errors"])
        parts.append("</ul>")
    if function.get("examples"):
        parts.append("<h2>Examples</h2>")
        for number, example in enumerate(function["examples"], 1):
            parts.append(f'<div class="example"><p class="example-title"><strong>Example #{number}</strong> {example["title"]}</p>')
            code = add_imports(example["code"])
            parts.append(code_block("qiq", code))
            if example.get("output") is not None:
                parts.append(output_block(example["output"]))
                examples.append((href, code, example["output"]))
            parts.append("</div>")
    if function.get("notes"):
        parts.append("<h2>Notes</h2>")
        parts.extend(f'<div class="note"><strong>Note:</strong> {note}</div>' for note in function["notes"])
    if function.get("see_also"):
        links = ", ".join(f'<a href="{see_also_href(name)}"><code>{name}</code></a>' for name in function["see_also"])
        parts.append(f"<h2>See also</h2><p>{links}</p>")
    write(href, layout(href, function["name"], "\n".join(parts), breadcrumbs_for(href)))


def build(examples):
    if os.path.isdir(OUT):
        shutil.rmtree(OUT)
    os.makedirs(OUT)
    shutil.copy(os.path.join(SRC, "style.css"), os.path.join(OUT, "style.css"))
    search_index = []

    for section, slug, label in LANGUAGE:
        title, fragment = read_language_page(slug)
        href = f"{slug}.html"
        body = render_fences(fragment, examples, href)
        write(href, layout(href, title, body, [(f"{LANGUAGE[0][1]}.html", "Manual"), ("#", section)]))
        search_index.append({"title": title, "url": href, "kind": section})
    # The manual opens at the introduction.
    write("index.html", '<!DOCTYPE html><meta charset="utf-8"><meta http-equiv="refresh" content="0; url=introduction.html"><title>qiq Manual</title><a href="introduction.html">qiq Manual</a>\n')

    # Globals: an overview, then each category and class page.
    overview = [
        "<h1>Globals</h1>",
        "<p>These are available in every file without an import, like PHP's built-in functions, and can't be redeclared: "
        "declaring your own <code>substr</code> is a compile error. Everything else is in a <a href=\"stdlib.html\">module</a> "
        "you import.</p>",
    ]
    for category in GLOBAL_CATEGORIES:
        overview.append(f'<h2><a href="{category_page(category)}">{category["title"]}</a></h2><p>{category["intro"]}</p>')
        overview.append(function_listing(category["functions"]))
    for href, title, summary, _ in GLOBAL_CLASSES:
        overview.append(f'<h2><a href="{href}">{html.escape(title)}</a></h2><p>{summary}</p>')
    write("globals.html", layout("globals.html", "Globals", "\n".join(overview), [("introduction.html", "Manual")]))
    search_index.append({"title": "Globals", "url": "globals.html", "kind": "Globals"})
    for category in GLOBAL_CATEGORIES:
        href = category_page(category)
        body = f'<h1>{category["title"]}</h1><p>{category["intro"]}</p>'
        body += add_imports_html(render_fences(category.get("details", ""), examples, href))
        body += "<h2>Functions</h2>" + function_listing(category["functions"])
        write(href, layout(href, category["title"], body, breadcrumbs_for(href)))
        search_index.append({"title": category["title"], "url": href, "kind": "Globals"})
        for function in category["functions"]:
            function_page(category, function, examples)
            search_index.append({"title": function["name"], "url": slug_of_function(function["name"]), "kind": function["purpose"]})

    # The standard library: an overview with every module's tree, then each
    # module's page, functions, and classes.
    overview = ["<h1>Standard library</h1>", f"<p>{stdlib.OVERVIEW}</p>", "<h2>Modules</h2>", '<ul class="module-tree">']
    for module in TOP_MODULES:
        overview.append(f'<li class="module"><a href="{module.href}"><code>{module.path}</code></a> — {module.title}'
                        + module_tree(module) + "</li>")
    overview.append("</ul>")
    write("stdlib.html", layout("stdlib.html", "Standard library", "\n".join(overview), [("introduction.html", "Manual")]))
    search_index.append({"title": "Standard library", "url": "stdlib.html", "kind": "Standard library"})
    for module in module_in_order():
        href = module.href
        names = [f["name"] for f, _ in module.functions] + [n for _, t, _, _ in module.classes for n in class_page_names(t)]
        example = ", ".join(names[:2]) if names else "..."
        body = f'<h1>{module.title}</h1><p class="import">Module <code>{module.path}</code>: <code>import {example} from "{module.path}";</code></p><p>{module.intro}</p>'
        if module.category is not None:
            body += add_imports_html(render_fences(module.category.get("details", ""), examples, href))
        if module.functions:
            body += "<h2>Functions</h2>" + function_listing([f for f, _ in module.functions])
        tree = module_tree(module)
        if tree:
            body += ("<h2>Classes and modules</h2>" if module.children else "<h2>Classes</h2>") + tree
        write(href, layout(href, module.path, body, breadcrumbs_for(href)))
        search_index.append({"title": module.path, "url": href, "kind": module.title})
        for function, category in module.functions:
            function_page(category, function, examples)
            search_index.append({"title": function["name"], "url": slug_of_function(function["name"]), "kind": function["purpose"]})

    for href, title, _, source in stdlib.CLASS_PAGES:
        body = add_imports_html(render_fences(source, examples, href))
        # The import line goes after the page's first paragraph.
        first = body.find("</p>")
        if first >= 0:
            body = body[: first + 4] + class_import_html(title) + body[first + 4 :]
        home = home_of(href)
        kind = home[1].path if home and home[0] == "module" else "Globals"
        write(href, layout(href, title, body, breadcrumbs_for(href)))
        search_index.append({"title": title, "url": href, "kind": kind})

    with open(os.path.join(SRC, "search.js"), encoding="utf-8") as file:
        script = file.read()
    write("search.js", f"const SEARCH_INDEX = {json.dumps(search_index)};\n{script}")
    return search_index


# ---------------------------------------------------------------------------
# --check: run the examples
# ---------------------------------------------------------------------------


def check(examples):
    if not os.path.exists(QIQ):
        raise SystemExit(f"--check needs a built compiler at {QIQ} (cargo build --release)")
    failures = 0
    for page, code, expected in examples:
        with tempfile.TemporaryDirectory() as work:
            source = os.path.join(work, "example.qiq")
            with open(source, "w", encoding="utf-8") as file:
                file.write(code + "\n")
            # With QIQ_DEBUG_MEMORY, a use of a freed value stops the example,
            # and an example that reaches its end must have leaked nothing
            # (as tests/programs.rs checks the test programs). Its report
            # isn't part of the output.
            environment = dict(os.environ, QIQ_DEBUG_MEMORY="1")
            result = subprocess.run([QIQ, "run", source], cwd=work, capture_output=True, text=True, env=environment)
            reports = [line for line in result.stderr.splitlines() if line.startswith("qiq memory: ")]
            stderr = "".join(line for line in result.stderr.splitlines(keepends=True) if not line.startswith("qiq memory: "))
            leaks = [line for line in reports if "ended early" not in line and not line.endswith(" 0 still referenced")]
            actual = (result.stdout + stderr).rstrip("\n")
            if actual != expected.rstrip("\n"):
                failures += 1
                print(f"FAIL {page}\n--- code\n{code}\n--- expected\n{expected}\n--- actual\n{actual}\n")
            elif leaks:
                failures += 1
                print(f"LEAK {page}\n--- code\n{code}\n--- {leaks[-1]}\n")
    print(f"{len(examples) - failures} of {len(examples)} examples print what the manual says")
    return failures == 0


def main():
    examples = []
    pages = build(examples)
    print(f"wrote {len(pages) + 1} pages to {os.path.relpath(OUT)}")
    if "--check" in sys.argv and not check(examples):
        sys.exit(1)


if __name__ == "__main__":
    main()
