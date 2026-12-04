# Spec maintenance tools

Scripts used to maintain the documents in `doc/spec/`. Run them from any
directory; they locate `doc/spec/` relative to their own path.

| Script | Purpose |
| --- | --- |
| `check_links.py` | Checks every relative markdown link (file and `#anchor`) under `doc/spec/`, skipping code and HTML comments. |
| `check_tables.py` | Checks GFM tables under `doc/spec/`: the header and delimiter rows must have the same number of columns, and no body row may have more cells than the header (usually an unescaped `\|` in a cell). |

Run both after every change. Each prints one line per problem and
`N problems`, and exits non-zero if there are any.
