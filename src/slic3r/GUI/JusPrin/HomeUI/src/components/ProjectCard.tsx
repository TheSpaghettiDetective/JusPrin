import { useCallback, useEffect, useRef, useState } from 'react';
import { t } from '@lingui/core/macro';
import type { ProjectInfo } from '../bridge/protocol';
import { projectHistoryLine, REPORT_OFFER } from '../history';
import { savedDate } from '../savedDate';
import { HistoryGlyph, MoreGlyph } from './Glyphs';
import { DeleteProject, ProjectMenu, RenameProject } from './ProjectMenu';
import type { MenuPlace, ProjectActions } from './ProjectMenu';

// A 4:3 thumbnail over a fixed footer: the title with when it was last saved,
// and the host's status line under it. Only a printing project is tinted and
// dotted -- a grey tint read as disabled and a filled status color hid the
// text, both tried and rejected in review.
//
// A project that ever sent or exported G-code has a print-history line under
// the footer (board history-05). It opens the history filtered to the project,
// so it is a control of its own beside the one that opens the project. When
// its latest G-code has finished and has no report, a second line under it asks
// how the print came out (board 8d) and opens the same history.
//
// The button over the picture, shown while the pointer is on the card, and a
// right click anywhere on the card open one menu (ProjectMenu).
export function ProjectCard({
  project,
  actions,
  highlighted = false,
}: {
  project: ProjectInfo;
  actions: ProjectActions;
  // Duplicate just made this project: its card takes the focus and shows it.
  highlighted?: boolean;
}) {
  const [menu, setMenu] = useState<MenuPlace>();
  const [dialog, setDialog] = useState<'rename' | 'delete'>();
  const [added, setAdded] = useState(false);
  const open = useRef<HTMLButtonElement>(null);
  const more = useRef<HTMLButtonElement>(null);
  const closeMenu = useCallback(() => setMenu(undefined), []);
  const closeDialog = () => {
    setDialog(undefined);
    more.current?.focus({ preventScroll: true });
  };

  useEffect(() => {
    if (!highlighted) return;
    open.current?.focus();
    setAdded(true);
  }, [highlighted]);

  const projectName = project.name;
  const openAtButton = () => setMenu({ kind: 'button', button: more.current!.getBoundingClientRect() });
  const printing = project.status.kind === 'printing';
  const saved = project.updatedAt ? savedDate(project.updatedAt) : '';
  const card = ['project-card', printing && 'printing', added && 'added'].filter(Boolean).join(' ');
  return (
    <>
    <div
      className={card}
      onContextMenu={(event) => {
        // In place of the web view's own menu.
        event.preventDefault();
        // The keyboard's menu key has no pointer.
        if (event.clientX === 0 && event.clientY === 0) openAtButton();
        else setMenu({ kind: 'pointer', x: event.clientX, y: event.clientY });
      }}
    >
      <button
        ref={open}
        type="button"
        className="project-card-open"
        onClick={() => actions.onOpen(project.id)}
        onBlur={() => setAdded(false)}
      >
        <span className="project-thumbnail">
          {project.thumbnailUrl ? (
            <img src={project.thumbnailUrl} alt="" />
          ) : (
            // A project without a preview keeps the same card height.
            <span className="project-thumbnail-empty" />
          )}
        </span>
        <span className="project-footer">
          <span className="project-title-row">
            <span className="project-title">{project.name}</span>
            {saved && <span className="project-date">{saved}</span>}
          </span>
          {project.status.text && (
            <span className="project-status">
              {printing && <span className="status-dot printing" aria-hidden="true" />}
              <span className="project-status-text">{project.status.text}</span>
            </span>
          )}
        </span>
      </button>
      <button
        ref={more}
        type="button"
        className="printer-menu-button project-menu-button"
        aria-label={t`More actions for ${projectName}`}
        aria-haspopup="menu"
        aria-expanded={menu !== undefined}
        onClick={() => (menu ? closeMenu() : openAtButton())}
      >
        <MoreGlyph />
      </button>
      {project.history && (
        <div className="project-history-lines">
          <button type="button" className="project-history" onClick={() => actions.onHistory(project.id)}>
            <HistoryGlyph />
            <span className="project-history-text">{projectHistoryLine(project.history)}</span>
          </button>
          {project.reportDue && (
            <button type="button" className="project-report" onClick={() => actions.onHistory(project.id)}>
              {REPORT_OFFER}
            </button>
          )}
        </div>
      )}
    </div>
    {menu && (
      <ProjectMenu
        project={project}
        place={menu}
        button={more.current}
        actions={actions}
        onClose={closeMenu}
        onRename={() => setDialog('rename')}
        onDelete={() => setDialog('delete')}
      />
    )}
    {dialog === 'rename' && <RenameProject project={project} onRename={actions.onRename} onClose={closeDialog} />}
    {dialog === 'delete' && <DeleteProject project={project} onDelete={actions.onDelete} onClose={closeDialog} />}
    </>
  );
}
