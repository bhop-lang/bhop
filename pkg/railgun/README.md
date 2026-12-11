### Images in the prompt

Copy a screenshot, focus Railgun’s prompt, and press **Ctrl+V**. Railgun reads the
clipboard on the machine where it is running (macOS pasteboard, `wl-paste` on
Wayland, or `xclip` on X11). Alternatively, use your terminal’s normal paste to
insert the path of a local PNG, JPEG, GIF, or WebP file. Other pasted text stays
in the editor.

Images appear above the prompt. Click the red **×** next to an image to remove
it, or press **Enter** to send the remaining images with or without text. A
prompt can contain up to four images of up to 8 MiB each. Sending an image
shares its contents with the configured model; use a vision-capable Responses
endpoint. The agent can also inspect an image from disk with `load_image(path,
reason)`.

### Conversation todos

`todo_set(todos, reason)` replaces the whole list. Each item has two string
fields, for example `{"status":"pending","text":"Review the diff"}`. Pass `[]`
to clear it. `todo_get(reason)` reads the current list without changing it.
The list belongs to the current conversation: it survives turns and automatic
compaction, but starting a new conversation clears it. A nonempty list appears
after the compaction summary and before the verbatim conversation tail.

### Agent skills

Place a `SKILL.md` in `.agents/skills/<name>/` under the current working
directory or your home directory. Start it with YAML frontmatter containing
`name` (matching the directory) and `description`, then write the instructions
in Markdown. For example, `.agents/skills/check-docs/SKILL.md`:

```markdown
---
name: check-docs
description: Check code examples when reviewing documentation changes.
---
Compare each changed example with the corresponding public API and tests.
```

`list_skills(reason)` returns names and descriptions; `load_skill(name, reason)`
reads one skill without running its scripts. A valid project skill wins over a
user skill of the same name. Disk discovery uses the native YAML-with-sanity profile (`pkg/yaml`), skips malformed
or unsupported frontmatter, and limits each file to 128 KiB. No Ruby runtime or
external parser is required. The reserved `code-review` skill is embedded.
