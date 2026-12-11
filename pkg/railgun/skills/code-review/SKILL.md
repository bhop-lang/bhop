---
name: code-review
description: Review a code change, plan checks from the actual implementation, and record evidence-backed findings as you go.
---
# Code review

1. Establish the review scope. Read the diff, surrounding implementation, relevant callers and tests **before** making a checklist. Identify what behavior changed, what must remain true, and which paths could break. Ask for scope if it is unclear.
2. Pick a fresh findings file under the workspace scratch directory from the system prompt, outside the checkout. Start it with the scope and revision. Use `todo_get`, preserve unrelated tasks, and use `todo_set` to add concrete checks derived from what you read. Include the findings file path in a todo so you can resume after compaction.
3. Work through each check, updating its status. As soon as you verify a finding, append it to the scratch file: file and line, triggering conditions, observed or reasoned impact, and supporting evidence. Record unresolved questions separately. Do not record secrets. Revisit the checklist if new code paths change the scope.
4. Before reporting, **reread the scratch file** and verify findings against the current code. Report actionable findings first, ordered by impact, with locations. Distinguish confirmed issues from open questions and untested paths. If there are no findings, say so and note what was checked. Do not reconstruct the report from memory.
