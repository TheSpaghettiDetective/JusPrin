import { useEffect, useLayoutEffect, useRef, useState } from 'react';
import { t } from '@lingui/core/macro';
import { Trans } from '@lingui/react/macro';
import type { ProjectInfo } from '../bridge/protocol';
import { lastSaved } from '../savedDate';
import { keepInDialog, moveInMenu } from './keyboard';

export interface ProjectActions {
  onOpen: (id: string) => void;
  onHistory: (id: string) => void;
  onRename: (id: string, name: string) => void;
  onDuplicate: (id: string) => void;
  onExport: (id: string) => void;
  onDelete: (id: string) => void;
}

// Where the menu opens: under the card's button and ending with it, or with
// its corner at the pointer that right-clicked the card.
export type MenuPlace = { kind: 'button'; button: DOMRect } | { kind: 'pointer'; x: number; y: number };

// Kept this far from the window's edges and from the button.
const EDGE = 8;
const GAP = 4;

// Along one axis: from `start` on, or ending at `end` where that runs out of
// the window, as a system menu does. Without room for either it is moved in.
function fit(start: number, end: number, size: number, room: number): number {
  const at = start + size > room - EDGE && end - size >= EDGE ? end - size : start;
  return Math.max(EDGE, Math.min(at, room - size - EDGE));
}

function placed(place: MenuPlace, menu: DOMRect): { left: number; top: number } {
  if (place.kind === 'pointer') {
    return {
      left: fit(place.x, place.x, menu.width, window.innerWidth),
      top: fit(place.y, place.y, menu.height, window.innerHeight),
    };
  }
  const left = place.button.right - menu.width;
  return {
    left: fit(left, left + menu.width, menu.width, window.innerWidth),
    top: fit(place.button.bottom + GAP, place.button.top - GAP, menu.height, window.innerHeight),
  };
}

// A project card's menu (boards main-03, main-14 and main-15). It is laid over
// the window rather than in the card, which clips what sticks out of it.
export function ProjectMenu({
  project,
  place,
  button,
  actions,
  onClose,
  onRename,
  onDelete,
}: {
  project: ProjectInfo;
  place: MenuPlace;
  // The card's own button, which closes the menu it opened.
  button: HTMLElement | null;
  actions: ProjectActions;
  onClose: () => void;
  onRename: () => void;
  onDelete: () => void;
}) {
  const menu = useRef<HTMLDivElement>(null);
  const [at, setAt] = useState<{ left: number; top: number }>();
  const printing = project.status.kind === 'printing';
  const projectName = project.name;

  useLayoutEffect(() => {
    setAt(placed(place, menu.current!.getBoundingClientRect()));
  }, [place]);

  // Hidden until it is placed, and a hidden row takes no focus.
  const isPlaced = at !== undefined;
  useEffect(() => {
    if (isPlaced) menu.current?.querySelector<HTMLButtonElement>('[role="menuitem"]')?.focus({ preventScroll: true });
  }, [isPlaced, place]);

  useEffect(() => {
    const outside = (event: Event) => {
      const target = event.target as Node;
      if (!menu.current?.contains(target) && !button?.contains(target)) onClose();
    };
    // The menu does not follow the card, so it closes when the card moves.
    document.addEventListener('pointerdown', outside);
    document.addEventListener('scroll', onClose, true);
    window.addEventListener('resize', onClose);
    return () => {
      document.removeEventListener('pointerdown', outside);
      document.removeEventListener('scroll', onClose, true);
      window.removeEventListener('resize', onClose);
    };
  }, [button, onClose]);

  const choose = (action: () => void) => () => {
    onClose();
    button?.focus({ preventScroll: true });
    action();
  };

  return (
    <div
      ref={menu}
      className="printer-menu project-menu"
      role="menu"
      aria-label={t`More actions for ${projectName}`}
      style={at ?? { left: 0, top: 0, visibility: 'hidden' }}
      onContextMenu={(event) => event.preventDefault()}
      onKeyDown={(event) => {
        if (event.key === 'Escape') {
          onClose();
          button?.focus({ preventScroll: true });
        } else {
          moveInMenu(event, menu.current!);
        }
      }}
      onBlur={(event) => {
        // No relatedTarget: a click in WebKit, which gives a button no focus
        // (PrinterMenu says more). To the card's button: its click closes.
        const to = event.relatedTarget;
        if (to && to !== button && !event.currentTarget.contains(to)) onClose();
      }}
    >
      <button type="button" role="menuitem" onClick={choose(() => actions.onOpen(project.id))}>
        <Trans>Open</Trans>
      </button>
      <button type="button" role="menuitem" onClick={choose(onRename)}>
        <Trans>Rename</Trans>
      </button>
      <button type="button" role="menuitem" onClick={choose(() => actions.onDuplicate(project.id))}>
        <Trans>Duplicate</Trans>
      </button>
      <button type="button" role="menuitem" onClick={choose(() => actions.onExport(project.id))}>
        <Trans>Export project 3MF…</Trans>
      </button>
      <button type="button" role="menuitem" disabled={!project.history} onClick={choose(() => actions.onHistory(project.id))}>
        <span className="menu-row-label"><Trans>Print history</Trans></span>
        {!project.history && (
          <span className="menu-row-meta">{t({ message: 'None yet', comment: 'Beside the greyed Print history row: the project has no print history yet' })}</span>
        )}
      </button>
      <span role="separator" className="menu-separator" />
      <button type="button" role="menuitem" className="danger" disabled={printing} onClick={choose(onDelete)}>
        <span className="menu-row-copy">
          <Trans>Delete…</Trans>
          {printing && <span className="menu-row-detail"><Trans>You can delete it after the print ends.</Trans></span>}
        </span>
      </button>
    </div>
  );
}

// The Rename window (board main-11). Two projects may have one name.
export function RenameProject({
  project,
  onRename,
  onClose,
}: {
  project: ProjectInfo;
  onRename: (id: string, name: string) => void;
  onClose: () => void;
}) {
  const [name, setName] = useState(project.name);
  const panel = useRef<HTMLDivElement>(null);
  const input = useRef<HTMLInputElement>(null);
  const trimmed = name.trim();

  useEffect(() => {
    input.current?.focus();
    input.current?.select();
  }, []);

  return (
    <div className="printer-dialog-shade">
      <div
        ref={panel}
        className="printer-dialog"
        role="dialog"
        aria-modal="true"
        aria-labelledby={`project-rename-title-${project.id}`}
        onKeyDown={(event) => keepInDialog(event, panel.current!, onClose)}
      >
        <h2 id={`project-rename-title-${project.id}`}><Trans>Rename project</Trans></h2>
        <form
          onSubmit={(event) => {
            event.preventDefault();
            if (!trimmed) return;
            if (trimmed !== project.name) onRename(project.id, trimmed);
            onClose();
          }}
        >
          <label htmlFor={`project-name-${project.id}`}><Trans>Project name</Trans></label>
          <input id={`project-name-${project.id}`} ref={input} value={name} onChange={(event) => setName(event.target.value)} />
          <div className="printer-dialog-buttons">
            <button type="button" className="button-secondary" onClick={onClose}><Trans>Cancel</Trans></button>
            <button type="submit" className="button-primary" disabled={!trimmed}><Trans>Save</Trans></button>
          </div>
        </form>
      </div>
    </div>
  );
}

// The question before Delete… (board main-12). Focus starts on Cancel: what is
// deleted does not come back.
export function DeleteProject({
  project,
  onDelete,
  onClose,
}: {
  project: ProjectInfo;
  onDelete: (id: string) => void;
  onClose: () => void;
}) {
  const panel = useRef<HTMLDivElement>(null);
  const saved = project.updatedAt ? lastSaved(project.updatedAt) : '';

  useEffect(() => {
    panel.current?.querySelector<HTMLButtonElement>('button')?.focus();
  }, []);

  return (
    <div className="printer-dialog-shade">
      <div
        ref={panel}
        className="printer-dialog confirmation"
        role="dialog"
        aria-modal="true"
        aria-labelledby={`project-delete-title-${project.id}`}
        aria-describedby={`project-delete-body-${project.id}`}
        onKeyDown={(event) => keepInDialog(event, panel.current!, onClose)}
      >
        <h2 id={`project-delete-title-${project.id}`}><Trans>Delete project?</Trans></h2>
        <div className="deleted-project">
          <span className="project-title">{project.name}</span>
          {saved && <span className="deleted-project-saved">{saved}</span>}
        </div>
        <p id={`project-delete-body-${project.id}`}>
          <Trans>
            Its chats, version history and print history are deleted too. Files you opened or exported stay where they are.
            This cannot be undone.
          </Trans>
        </p>
        <div className="printer-dialog-buttons">
          <button type="button" className="button-secondary" onClick={onClose}><Trans>Cancel</Trans></button>
          <button
            type="button"
            className="button-danger"
            onClick={() => {
              onDelete(project.id);
              onClose();
            }}
          >
            <Trans>Delete</Trans>
          </button>
        </div>
      </div>
    </div>
  );
}
