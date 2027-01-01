# Local autosave and version history

JusPrin saves authored projects in the application data directory under
`jusprin/projects/<project-id>/`. The project ID is independent of the source
filename. Opening an external 3MF or model imports it into a managed draft;
autosave never overwrites the source. **Saved** means the printable
project checkpoint and the current JusPrin document are durable. A 3MF is written
to a user-selected path only through **Export project 3MF…**. A copied 3MF does
not include local versions, conversations, or attachments.

The project header's actions menu exposes the save state, version history,
recent local projects, and export. Version history restores an earlier model
and its effective project settings. The native window title shows the managed
project name and the same save state as the header. Orca's dirty asterisk
does not represent whether the local project has been saved. Before restoring,
JusPrin saves and pins
the current version, then records the restore as a new version, so the prior
state remains available. Each older timestamp has a separate Restore button;
clicking the timestamp does nothing, and Restore asks for confirmation. Document
edits do not add versions.
Conversations with each chat's intent and plan, audit, and completed print
records remain in the current document; restoring a model marks the active
chat's plan for reassessment. Region descriptions follow the model: each
version records the list it was saved with, and restoring it brings that list
back. Restoring a model does not undo physical prints or change
global printer facts. Agent
mutations save and pin their actual
before-state. Outside a model turn they save again after the edit; inside a
turn the turn's end saves once for all its edits.

## Storage and recovery contract

The restoration rules above describe ordinary Version history. **Restore and
resume** is a separate chat transition. Each chat owns its print's purpose and
plan; the project's current ones are the active chat's. A chat's checkpoint
holds a model-version reference and a structured setup summary of the moment
it was left. Browsing an older chat does not change the working project.
Resuming it saves and pins the outgoing state, restores the model with its
region descriptions, and activates that chat, whose intent and plan never left
it, only after the new document is durable. Other conversations, audit and print
records, and global printer facts remain. This does not add a full project-
document copy to model versions or make document edits create model versions.
Ordinary Version history remains model-only and does not activate an older
chat. An interrupted chat transition leaves a durable pending marker and
blocks that managed project for explicit recovery on restart.

Each model version has Orca backup-format metadata and a manifest of object
resources. It has no copy of the project document. Unchanged object resources are referenced rather
than serialized again. Changed objects are serialized with Orca's split-model
writer into immutable ZIP resources. A renamed object can reuse its resource;
materialization relabels its entry for Orca's native restore loader. Metadata
and each resource are checked for required entries and geometry. The live
Orca backup directory and an imported source file are never version-store
dependencies.

All project records advance one `current-state.json` document without creating
a model version. The document is atomically replaced after 1.5 seconds without
a change, or within 15 seconds during a continuous stream. Agent and project
boundaries wait for the write. Attachments are written once before their
document references become durable. A model checkpoint
ensures the current document is durable before it publishes a new `HEAD`.

## Save classification

The autosave controller observes two independent kinds of change. Native
geometry, transforms, paint, plates, and effective project settings can change
what an earlier printable project reconstructs and therefore create a model
version. A change to the region descriptions makes one too, since a version
records them. Document changes, including streamed Agent messages, drafts,
intent, plans, audit records, and print facts, update only the current
document. `docRevision` is a signal to coalesce that write; neither
it nor document contents participate in model-version equality. A workspace
event can prompt a model check, but cannot make unchanged checkpoint content
into a new version.

OrcaSlicer always holds a project, and it starts with an empty one. That empty
project stays in memory: a project is saved when a model is present, or when it
was saved before. Nothing else on an empty plate saves it, neither a chat, a
typed draft, a setting edit, a preset choice nor a tool. All of that is lost on
restart or when a file is opened, unless a model comes first, which saves the
project with its chats so far. An agent action on the empty project has no
version to go back to, so undoing its first import means deleting the object.
Attachments and a chat's pictures go to the project's folder as they come. A
project left with nothing saved removes that folder; a crash can leave one
behind, which has no `HEAD` and so no card. Home lists a project if any of its
versions holds a model.

A project's directory and its lock are created by its first write, so a
blank project nothing was saved for leaves no directory behind. That first
write fails if another instance saved the same project identity in the
meantime. A single writer owns each project through an OS file lock. It writes and
flushes the current document and changed resources before publishing a version directory,
then atomically replaces `HEAD` with the ordered committed-version index.
POSIX also synchronizes containing directories; Windows flushes individual
files and uses `MoveFileExW` with `MOVEFILE_WRITE_THROUGH`. Restart discards
unfinished staging, unindexed versions, unreachable resources, and old
disposable restore directories. If saving
fails, the current model stays open, the header reports a local save failure,
and the next save retries it. A project folder that can no longer be read or
written is such a failure: the version list is read once when the project
opens and then kept in memory, so the Agent page and Version history keep
working from it while every save is refused, and saving resumes on the next
retry once the folder is available again.

Home, the File menu's Open recent and print tracking show the saved projects
from one list kept in memory (`SavedProjects.hpp`). Reading it takes as long as
the disk needs, so it is read on a thread of its own: at startup, when Home or
the File menu is shown, when the window becomes active, and when the open
project changes. It is only shown: opening a project reads that project's
files, so a list that is behind opens nothing old. Home shows its
printers meanwhile, and shows the projects once they are read. Never read the
projects folder on the GUI thread for a list: a window frozen for a minute at
startup makes WebView2 give up on the Agent page and Home. A later read opens
only the projects whose files changed. The list takes no project's lock and
writes nothing, so a project open in another window is listed too; opening it
says that it is open there. The open project's card comes from memory. A
project with no picture of its own gets the one in the `.3mf` it was opened
from, looked for once in each run on another thread.

A project whose folder cannot be read is left out of the list, like a damaged
one. If the projects folder
itself cannot be read, Home says the projects couldn't be loaded instead of
showing an empty gallery, and keeps reading the folder while it is on
screen, so the projects reappear once the folder is readable; the header's
Recent projects menu says they couldn't be loaded. Opening a file while the
projects folder cannot be read stops before anything is replaced, because
whether the file was opened before cannot be told: a person is told so, and
the Agent's `project_open` fails with `local_save_failed` saying why.

Project replacement is blocked until the live
state is saved. Explicit export validates a temporary 3MF before replacing
its destination.

A 3MF carries no chats. Each time OrcaSlicer replaces its project (a new
project, an opened file), its notice carries a new session number,
and the chat starts a fresh project document with a new identity. Nothing else
starts one, and OrcaSlicer's temporary project folder is never consulted.
Reopening a project from Home, restoring a version and running a calibration
test also replace OrcaSlicer's project, but continue the same document.
Autosave skips its tick while a file is still opening, so nothing is saved into
the old project from a half-opened one.
When a file opened as a project matches a saved project, JusPrin asks whether
to create another project or open the existing one directly. A project
remembers the file it was opened from (`openedFrom`) and that file's MD5 then
(`openedDigest`) in each version manifest: a .3mf from its project path, a model
file the agent's `project_open` opened as a new project from the path it gave.
Every way a person opens a .3mf asks, because the check sits in
`Plater::load_project` (File > Open Project, recent files, Finder, Home's
Open…, drops on Home and on the Prepare canvas); the
agent's `project_open` returns the question as `opened_before` and takes the
answer as `openedBefore`. A file whose MD5 differs is a likely new export, so
the question says so and defaults to a new project; otherwise it defaults to
the saved one. Adding a file to the open project (Add model…, File > Import,
the agent's `object_import`) never asks. If several
projects match, it continues the current one when it came from that file;
otherwise it opens the most recently updated match. Which ways in open a file
as a new project and which add to the open one is decided in
[Opening and importing files](architecture.md#opening-and-importing-files).
The project document has one schema version and no migration (the project is
not live yet): a document of any other version, like a corrupt one, is
replaced by a fresh document. The local store reads only its current index,
manifest and current-document formats.
Recent projects appear on Home and in the header menu. Selecting one
opens its managed version even when its imported source file has been removed.
Nothing reopens on startup: the app starts on Home with a blank project behind
it, and a saved project opens only when the person picks it.

A project's card on Home has a menu that works on the open project and on a
closed one. A closed one is opened by its store alone, under its lock, so one
another window has open is refused:

- **Rename** rewrites `projectName` in the latest version's manifest, the one
  change a committed manifest ever takes. The versions after it take the name
  over; the version's time and the earlier versions keep theirs.
- **Duplicate** starts a project with a new identity from the latest version
  alone: its model, and the current document with its chats and the files and
  pictures they name. The earlier versions, the G-code records and the kept
  G-code stay with the original, and so does the file it was opened from, so
  opening that file again leads to the original. A chat left at an earlier
  version cannot be gone back to in the copy.
- **Export project 3MF…** opens the project behind Home, because OrcaSlicer
  writes the 3MF of the project it has open.
- **Delete** replaces the open project with an empty one first, without saving
  it. `HEAD` is removed before anything else, so a file the system keeps leaves
  no card. A project that is printing is not deleted: the print's outcome would
  have no record to go to.

## Chosen defaults and limits

- The controller checks a lightweight native state signature every 2 seconds
  and waits 1.5 seconds after an observed model edit before starting a background
  model save. Document changes use the coalesced state write described above;
  they never call Orca's 3MF exporter. An unchanged project does not run the
  exporter. Project replacement and Agent boundaries save synchronously.
- While the JusPrin shell owns managed autosave, Orca's automatic backup timer
  and object-mesh backup cache are suspended. The configured backup interval is
  left intact and resumes if the shell is detached. Manual 3MF export remains
  available.
- Retention aims for at most 200 versions and 4 GiB per project. These are
  soft limits: the current version, pinned versions, and Agent operation
  references survive even when they exceed the budget. Unreferenced object
  resources and attachments are removed after the retained index is durable.
- A support, seam, color, or fuzzy paint edit can serialize the whole painted
  object because Orca stores triangle paint with its mesh. The coherence
  spike measured about 31 MB and 6.7 seconds of worker time for a large paint
  edit; this is a fixture measurement, not a latency guarantee.
- History is local to this application data directory. There is no portable
  history export or automatic cloud synchronization.

## Verification

The native workspace harness checks the current document across historical
model restores, selective resources, all four paint
channels, empty restore, corrupt and missing resource rejection, export
replacement, locks, retention, and attachment reachability. The shell harness
checks streamed replies without per-word model exports, legacy adoption,
failed-save behavior, restore, restart, and Agent
boundaries. Its `--unavailable-storage` mode takes away access to the open
project's folder (through the folder's access list on Windows, where POSIX
permission bits are not enforced), then checks that saves are refused and
reported, the page and version list keep working, and saving resumes once
access returns. It then does the same to the whole projects folder, checks
that a person's and the Agent's open of a file stop and say why, and that
Home reports it and fills the gallery in by itself once access returns. Separate process tests stop publication after resources, version,
and `HEAD`, then verify recovery in a fresh process. These checks run on macOS;
Windows and Linux runtime behavior still needs platform verification before
those builds are released.
