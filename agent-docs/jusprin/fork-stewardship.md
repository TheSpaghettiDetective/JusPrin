# Fork stewardship

**Status:** Required discipline for every change to an upstream-owned file on `jusprin-dev`.

JusPrin is a long-lived fork. Every line it changes in an OrcaSlicer-owned file is a line it re-resolves at every rebase, forever, by a person who was not there when the line was written. The rules below exist to keep that permanent cost small and, where it cannot be small, to keep it visible.

One question generates all of them: **after this change, what does the fork own?**

- Owning *product policy* is safe. It is ours, upstream will never write it, and it lives in our files.
- Owning a *small neutral seam* is acceptable. It is the kind of thing upstream might plausibly have written itself, so it survives refactors and could be contributed back.
- Owning *upstream's behavior* is the expensive kind. It commits us to re-deriving upstream's intent forever, and the day we take ownership is usually the day the behavior quietly diverges.

Two mechanical facts drive everything else. Git merges text, not meaning: it conflicts when two sides touch the same or adjacent lines, and it stays silent when they touch different lines even if the result is nonsense. And a conflict is a *stop* — a human is forced to look — while silent divergence is unbounded and invisible. Conflicts are therefore not the enemy. Unnoticed drift is, and conflicts that resolve wrongly are.

## The ten principles

### 1. Conflict probability is about where you write, not how much

**Rule.** Place fork edits where upstream rarely writes, and keep the number of distinct sites low.

**Mechanism.** Risk is roughly *how often upstream edits this region* times *how much of the region you occupy*, summed over every place you touched. Each site is an independent draw. New files have probability zero, so their size is free; one line inside a function upstream is actively reworking is expensive.

**The test.** How many separate places does this change touch, and how busy is each one? Would one seam deliver the same capability?

**Violation.** Delivering a single capability through a dozen scattered notification lines across several upstream files, when one funnel that every path already passes through would have carried them.

### 2. A clean merge is not a safe merge

**Rule.** Prefer edits that are locally correct over edits that participate in upstream's control flow.

**Mechanism.** Git merges text. If your edit's correctness depends on the code around it — an ordering, a guard, an early return, an invariant nobody wrote down — upstream can restructure the surroundings, the merge succeeds, and your edit now runs under assumptions that no longer hold, with no signal at all.

**The test.** If upstream restructures the code around this hunk, do I get a conflict or silence? If silence, would any test catch it?

**Violation.** Moving a member out of a constructor's initializer list because a callback can fire mid-construction. Nothing in upstream's code records that invariant, so a future cleanup restores the old form with no conflict and no error.

### 3. Add to upstream's code; do not revise it

**Rule.** Append, insert, and call. Do not rewrite upstream functions or change their signatures.

**Mechanism.** An additive hook fails gracefully: when it conflicts, the resolution is "keep both," and anyone can do that correctly. A rewritten function fails badly: every future upstream change to it is a conflict whose resolution requires re-deriving two intents at once, in code no longer shared with upstream. Rewriting subtle logic also tends to change it, and you find out later.

**The test.** Does upstream's line survive my change? If I deleted or replaced one, why could I not have added next to it?

**Violation.** Replacing OrcaSlicer's undo and redo implementations with fork-owned equivalents in order to learn whether the history position moved. Re-expressing the vendor-specific snapshot walk silently dropped one of its branches. An additive helper that reports the result, leaving upstream's functions untouched, would have answered the same question.

### 4. Own the policy; borrow the mechanism

**Rule.** No product name, color, dimension, or product-specific decision in an upstream-owned file. Upstream files may gain small neutral capabilities; the policy that uses them lives in fork-owned code.

**Mechanism.** Product specifics in upstream files are permanent divergence: they can never be upstreamed and never dropped, so they must be re-resolved forever. A neutral capability — a flag, a getter/setter pair, an event — reads like something upstream could have written, which is exactly why it survives refactors.

**The test.** Would this addition look reasonable in an upstream pull request, with no explanation of our product?

**Violation.** A product-named enum value inside a rendering class, or product decisions embedded in an upstream mouse handler. The fix is a neutral options struct plus a fork-owned controller that applies our policy.

### 5. One seam beats many touch points

**Rule.** Find the single place every path already passes through, and put the fork's line there.

**Mechanism.** Each touch point is an independent conflict draw and an independent thing a future resolver must understand. Collapsing many small recurring costs into one is worth some indirection.

**The test.** Do all the paths I am hooking already converge somewhere downstream? Is there one function that runs exactly when the thing I care about has happened?

**Violation.** Publishing a history-changed event from undo, from redo, and from both history-navigation entry points, when all four funnel through a single update function that runs only on a successful move.

### 6. One shared implementation is worth a guaranteed conflict

**Rule.** When the alternative is two copies of the same behavior, keep the shared path and accept that it will conflict.

**Mechanism.** A conflict is a stop; drift between two copies is silent and unbounded. Trading an invisible risk for a visible, small, recurring one is a good trade.

**The test.** Where did the logic I removed actually go? A move has one implementation; only a duplication risks divergence. If I wrote new behavior beside an existing upstream path rather than calling it, upstream's future improvements will never reach our users.

**Violation.** Writing a second object-duplication routine next to OrcaSlicer's clipboard path and pointing an existing dialog at it. Reusing the existing path — extending it where it was too narrow — keeps one implementation.

### 7. Unavoidable conflicts must be easy to resolve correctly

**Rule.** When you must delete or relocate an upstream line, say at the site what moved, where it went, and what a future rebase must carry across.

**Mechanism.** The real cost of a conflict is not the stop; it is the chance of resolving it wrongly. Appending near an upstream line yields a conflict whose obvious resolution — keep both — is right. Deleting an upstream line yields a conflict whose obvious resolution — take mine, the logic moved — silently discards whatever upstream did to that line in the meantime.

**The test.** Six months from now, is the natural resolution of the conflict I am creating the correct one? If not, what does the resolver need to read to get it right, and is that text next to the conflict?

**Violation.** Removing an upstream snapshot label that upstream later localized. Git stops for a human, but the intent-faithful resolution throws the translation away, and nothing at the site says otherwise.

### 8. Do not diverge where you gain nothing; converge where upstream already went

**Rule.** No gratuitous formatting, reordering, or whitespace differences. Before reverting a cosmetic difference, compare against current upstream — it may have made the same change.

**Mechanism.** Every valueless difference is a conflict site that buys nothing. And if upstream has independently arrived at your version, "fixing" it back creates divergence rather than removing it. Adopting a change upstream has already made converges the two trees early and makes the eventual conflict resolve itself.

**The test.** Does this difference carry meaning? Has upstream already made it?

**Violation.** Consuming a shared blank line in a list of build subdirectories, where upstream also appends entries.

### 9. Verify the risk claim instead of reasoning about it

**Rule.** Before asserting that a change is or is not rebase-risky, check it. Three checks, each one command: does git actually conflict there; has upstream already converged on the same change; is the change a move or a duplication.

**Mechanism.** A coherent story about fork risk is not a true one, and every one of these is cheaper to check than to argue about. Reasoning alone reliably produces confident, wrong claims — that a lost change is "silent" when git stops for it, that a move is a "duplication," that a cosmetic difference is gratuitous when upstream shares it.

**The test.** Did I run the simulation, or am I describing what I expect it to say?

**Violation.** A report that lists which files are rebase-sensitive and calls the change narrow, without having run the merge simulation that would have found two lossy resolutions waiting in it.

### 10. Take each upstream release by merging from the release we last took

**Rule.** Take a new upstream release with a merge whose base is the upstream release the fork last took. Never run a plain `git merge` of upstream, and never rewrite the fork's history to take a release.

**Mechanism.** The fork follows upstream's release branches, and each release branch splits off upstream's development line on its own. A plain merge picks the common ancestor itself, a development-line commit from before both release branches. Its conflict list is then everything that differs between the two release branches: vendor profiles, translations, CI files, none of it ours. Naming the last release we took as the base limits the merge to the fork's own changes. That gives the same conflicts a replay would hit, resolved once, with no commits rewritten, so branches in progress merge forward without a rebase. Measured on 2026-11-07, going from v2.4.2 to v2.5.0: 22 conflicted files either way, and a branch in progress merged into the trial result with no conflicts.

**How.** In a worktree on a new branch from `jusprin-dev`, the development branch:

```bash
git rev-parse <new release>^{commit} > "$(git rev-parse --git-dir)/MERGE_HEAD"
git merge-recursive <last release taken> -- HEAD <new release>
```

Resolve the conflicts, then `git commit`. A later patch release on the same release branch, such as 2.5.1 after 2.5.0, needs no override: a plain `git merge` finds the right base.

Once the merge builds, do both of these before it lands. Changed behavior causes no conflict and often no compile error, so nothing else points to it.

1. **Compare what JusPrin depends on.** List every OrcaSlicer function, page and dialog that JusPrin code uses, in `src/slic3r/GUI/JusPrin/` and in the lines the fork added to OrcaSlicer's own files. Compare each one between the two releases:

   ```bash
   git diff <last release taken> <new release> -- <file>
   ```

   Look for a parameter added or moved, a list that now leaves something out, a call that now returns early, an object that is no longer complete when its constructor returns, and reworded text that our code matches. Where something changed, check every place JusPrin uses it, including any copy of an OrcaSlicer page that JusPrin creates itself. Fixing only the uses that fail to compile is not enough.

2. **Run every automated mode of the shell harness, not only its default run.** The modes are the `--` options `tests/shell/shell_harness.cpp` reads. Leave out only those that need a person, a real printer or a live AI service, and name the ones left out in the merge commit. Run the same modes on the commit before the merge, so a mode that was already failing is repaired instead of being mistaken for noise. Every JusPrin window built on an OrcaSlicer page needs a check that opens it and looks for real content, such as the printer's name or its controls; add the check if it is missing.

The 2.5.0 merge did no such comparison and ran only the default run and a few other modes. OrcaSlicer had begun building its Device page in steps, and JusPrin's printer window, which creates its own copy of that page, never ran them. It compiled, no test opened it, and people got a window that said "No printer". In the same release `toggle_print_fff_options` gained a number before its true/false argument, so JusPrin's `true` was read as 1, and `get_my_machine` stopped finding printers of another connection type.

**The test.** Is the merge base the release we last took, and not a commit on upstream's development line? Has every OrcaSlicer part JusPrin uses been compared between the two releases, and has every automated harness mode run?

**Violation.** `git merge upstream/main` or `git merge v2.5.0` with no base given. Each produces thousands of conflicts in files JusPrin never edited.

## Before you finish

A change that touches upstream-owned files is not done until this is recorded in the handback or pull request:

1. **The rebase simulation and its result.** Run it against the newest upstream release, with the release the fork last took as the base (rule 10), and name both endpoint commits — measurements are not reproducible otherwise.

   ```bash
   git merge-tree --write-tree --merge-base=<last release taken> <newest upstream release> HEAD
   ```

   For each conflicted file, state whether the natural resolution is correct or lossy. A lossy one is a defect to fix now, not a note for later.

2. **An account of every upstream line deleted or rewritten.** Where the logic went, and why an additive form was not possible.

3. **A statement of what the fork now owns.** Policy, a neutral seam, or upstream behavior. The third needs an explicit justification.

An automatic merge is evidence about today's text. It is not proof that a future rebase will merge, and never proof that the merged result behaves correctly. After every upstream update, run the focused contract tests, the full native build, the real multi-plate workflow, native gizmo input, and the stock-behavior regression checks. After taking a release, also do the comparison and the harness runs in rule 10.

## This fork's terrain

Facts specific to OrcaSlicer, worth knowing before choosing where to put a seam. They change over time; re-measure rather than trusting these.

`Plater.cpp` is by far the busiest file the fork touches, followed by the central `src/slic3r/CMakeLists.txt`, `GLCanvas3D.cpp`, and `PartPlate.cpp`. `GLToolbar` and `GLGizmosManager` are quiet. File-level churn is only a first approximation: some functions inside `Plater.cpp` have not been touched upstream in the entire life of this fork, and a seam there is far cheaper than the file's overall rate suggests. Measure the function, not just the file.

Some native state is shared rather than owned by one object. OrcaSlicer's collapse toolbar belongs to `Plater` and is used by both the Prepare and Preview canvases, so a per-canvas guard cannot save and restore it correctly. Shared state needs one owner at the shared lifetime boundary, and exact restoration needs a getter as well as a setter.

`MainFrame`'s Notebook is cheaper to wrap than to dismantle. Dozens of
upstream predicates — menu and shortcut enabling, `can_delete`, slice status
updates, undo/redo gating — key off `m_tabpanel->GetSelection()`, so removing
or reparenting the Prepare/Preview pages breaks them with no conflict and no
error. A shell gets a tabless full-window layout for free instead: hide the
strip via the public `GetBtnsListCtrl()` (wxBookCtrlBase gives a hidden
controller zero size, so pages fill the client area), and the stock slice and
print side buttons disappear with it because `ButtonsListCtrl` reparents them
into the strip at construction. The Phase 1 production shell reached a
19-added-line upstream footprint this way where the POC's reparenting shell
needed edits across eight upstream files.

The same measurement gives the rule for every fork-owned screen that comes
after the shell. OrcaSlicer's surfaces (the stock homepage, Prepare, Preview,
Monitor, the settings tabs) stay inside the Notebook, because their
correctness depends on it. Fork-owned surfaces (the header, the Agent pane,
Home, and whatever follows) live outside it, as siblings of the Notebook in a
fork-owned sizer, shown and hidden by the shell. The shell *reads* the
Notebook's selection to decide what to show and *never edits its page list*:
no `RemovePage`, `InsertPage`, or reparenting of a stock page. Removing or
replacing a page hands the fork the meaning of that index. Upstream keeps
addressing it by number — `tpHome` as a dialog parent, the target of
`EVT_LOAD_URL`, the tab `post_init` returns to — and every one of those lands
on the fork's widget with no conflict and no error. If a fork surface truly
must be a page, append it last, where no upstream code addresses it.

Navigation between screens stays a Notebook selection change even when the
screen being left is fork-owned. Menu and shortcut enabling, undo and redo
availability, and slice-status updates all read `GetSelection()`, so the
selection must remain the one record of which OrcaSlicer surface is active.
Showing Prepare any other way leaves those predicates answering for the wrong
page, silently.

Some stock behavior is already exposed as an event idiom rather than a
function. Upstream itself drives plate slicing from two places with the same
sequence — the slice button and the Cmd+R shortcut both run
`plater->update(true, true)`, post `EVT_GLTOOLBAR_SLICE_PLATE` to the Plater,
and select the Preview tab — so fork code may repeat that short dispatch
without violating the shared-implementation rule; the behavior itself stays
owned by Plater's event handler.

Historical measurements and the incidents behind several of these rules are in the [OrcaSlicer integration guide](orca-integration-guide.md) and, for the spike era, in the [POC reference](poc-reference.md).
