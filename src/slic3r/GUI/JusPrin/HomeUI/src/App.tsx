import { useCallback, useEffect, useMemo, useReducer, useState } from 'react';
import type { DragEvent } from 'react';
import { t } from '@lingui/core/macro';
import { Trans } from '@lingui/react/macro';
import { BridgeClient, ConnectionState, Transport } from './bridge/client';
import type { HistoryEntry } from './bridge/protocol';
import { ProjectCard } from './components/ProjectCard';
import { PrinterCard } from './components/PrinterCard';
import { ConfirmDialog } from './components/ConfirmDialog';
import { PrintHistory } from './components/PrintHistory';
import { PrintReportForm } from './components/PrintReportForm';
import type { PrintHistoryActions } from './components/PrintHistory';
import type { PrinterActions } from './components/PrinterMenu';
import type { ProjectActions } from './components/ProjectMenu';
import { ChevronDownGlyph, HistoryGlyph, PlusGlyph, SearchGlyph, SettingsGlyph, UploadGlyph } from './components/Glyphs';
import { Lockup } from './components/Lockup';
import { Onboarding } from './components/Onboarding';
import { AgentGroup } from './components/AgentGroup';
import { UpdateCard } from './components/UpdateCard';
import { initialState, reduce } from './state/store';
import type { Screen } from './state/store';
import { applyAppearance } from './tokens';

// What Open… and a drop open, as OrcaSlicer's own file dialog filters them.
const FORMATS = ['STL', '3MF', 'STEP', 'OBJ', 'AMF', 'SVG', 'ZIP'];

// Search and sort earn their place once the gallery is too long to scan.
const SEARCH_FROM = 8;

type SortOrder = 'recent' | 'name';

// A new screen of the history starts from its own filters, not the last one's.
function screenKey(screen: Screen): string {
  return JSON.stringify(screen);
}

function readAsDataUrl(file: File): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(typeof reader.result === 'string' ? reader.result : '');
    reader.onerror = () => reject(reader.error ?? new Error('read failed'));
    reader.readAsDataURL(file);
  });
}

// Home is the screen before a project: a bar with the JusPrin lockup › Home,
// then the gallery in the width that is left and the printer column as a
// fixed rail.
// The page draws that bar itself because the shell hides its project header
// while Home is on screen: those controls act on an open project.
export function App({ getTransport }: { getTransport: () => Transport | null }) {
  const [state, dispatch] = useReducer(reduce, initialState);
  const [query, setQuery] = useState('');
  // The G-code whose print report form is open.
  const [reporting, setReporting] = useState<string>();
  const [sort, setSort] = useState<SortOrder>('recent');

  const client = useMemo(
    () =>
      new BridgeClient({
        getTransport,
        onEnvelope: (envelope) => dispatch({ kind: 'envelope', envelope }),
        onConnectionChange: (connection: ConnectionState, detail?: string) =>
          dispatch({ kind: 'connection', state: connection, detail }),
      }),
    [getTransport],
  );

  useEffect(() => {
    client.start();
  }, [client]);

  // Each action clears the last refusal first: its message was about the
  // previous request, not this one.
  const printerActions = useMemo<PrinterActions>(() => {
    const send = (
      type:
        | 'open_printer_settings'
        | 'ask_about_printer_settings'
        | 'rename_printer'
        | 'remove_printer'
        | 'connect_printer'
        | 'calibrate_printer',
      payload: object,
    ) => {
      dispatch({ kind: 'printer_action' });
      client.send(type, payload);
    };
    return {
      onConnect: (id) => send('connect_printer', { id }),
      onOpenSettings: (id) => send('open_printer_settings', { id }),
      onAskAboutSettings: (id) => send('ask_about_printer_settings', { id }),
      onCalibrate: (id) => send('calibrate_printer', { id }),
      onRename: (id, name) => send('rename_printer', name === undefined ? { id } : { id, name }),
      onRemove: (id) => send('remove_printer', { id }),
    };
  }, [client]);

  useEffect(() => {
    applyAppearance(state.appearance);
  }, [state.appearance]);

  // The host lists projects newest first, which is the Recent order.
  const searchable = state.projects.length >= SEARCH_FROM;
  const shown = useMemo(() => {
    const needle = searchable ? query.trim().toLocaleLowerCase() : '';
    const matching = needle
      ? state.projects.filter((project) => project.name.toLocaleLowerCase().includes(needle))
      : state.projects;
    return searchable && sort === 'name' ? [...matching].sort((a, b) => a.name.localeCompare(b.name)) : matching;
  }, [state.projects, searchable, query, sort]);

  // The Print history asks for its entries each time it opens, and again
  // whenever the host's state moves under it: a print started or finished.
  const onHistory = state.screen.kind === 'history';
  useEffect(() => {
    if (onHistory) client.send('history_request', {});
  }, [client, onHistory, state.stateCount]);

  // The shell's own Ctrl+, cannot see keys while this page has the focus.
  useEffect(() => {
    const onKey = (event: KeyboardEvent) => {
      if ((event.ctrlKey || event.metaKey) && event.key === ',') {
        event.preventDefault();
        client.send('open_preferences', {});
      }
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [client]);
  // As with the printer actions, a new request clears the last refusal.
  const onboardingAction = useCallback((type: string, payload: object = {}) => {
    dispatch({ kind: 'onboarding_action' });
    client.send(type, payload);
  }, [client]);

  if (state.connection !== 'connected' && !state.loaded) {
    return (
      <div className="app connecting">
        <h1><Trans>Connecting…</Trans></h1>
        <p><Trans>Starting Home.</Trans></p>
        {state.connectionDetail && (
          <details>
            <summary><Trans>Diagnostics</Trans></summary>
            <p className="footnote">{state.connectionDetail}</p>
          </details>
        )}
      </div>
    );
  }

  if (state.onboarding?.visible) {
    return (
      <div className="app">
        <Onboarding
          onboarding={state.onboarding}
          appearance={state.appearance}
          error={state.onboardingError}
          onAction={onboardingAction}
        />
      </div>
    );
  }

  const openHistory = (filter: { projectId?: string; printerId?: string } = {}) =>
    dispatch({ kind: 'show', screen: { kind: 'history', back: 'home', ...filter } });

  if (state.screen.kind === 'history') {
    const screen = state.screen;
    const actions: PrintHistoryActions = {
      // A leaf: back to the gallery, or to the project that opened it.
      onBack: () => (screen.back === 'project' ? client.send('history_back', {}) : dispatch({ kind: 'show', screen: { kind: 'home' } })),
      onOpenProject: (id) => client.send('open_project', { id }),
      onOpenInChat: (entry: HistoryEntry) =>
        client.send('open_in_chat', { projectId: entry.projectId, conversationId: entry.conversationId, markerId: entry.markerId }),
      onPrintAgain: (entry: HistoryEntry) => client.send('print_again', { projectId: entry.projectId, hash: entry.hash }),
      onExport: (entry: HistoryEntry, beside?: string) =>
        client.send('export_gcode', { projectId: entry.projectId, hash: entry.hash, ...(beside ? { beside } : {}) }),
      onReport: (entry: HistoryEntry) => {
        dispatch({ kind: 'report_form_reset' });
        setReporting(entry.hash);
      },
    };
    const reportedEntry = state.history?.find((entry) => entry.hash === reporting);
    return (
      <>
        <PrintHistory key={screenKey(screen)} screen={screen} entries={state.history} problem={state.projectsProblem} printers={state.printers}
          reportsOffered={Boolean(state.reportsOffered)} actions={actions} />
        {reportedEntry && (
          <PrintReportForm
            entry={reportedEntry}
            photo={state.reportPhoto}
            photoProblem={state.reportPhotoProblem}
            result={state.reportResult?.hash === reportedEntry.hash ? state.reportResult : undefined}
            onChoosePhoto={() => client.send('print_report_choose_photo', {})}
            onRemovePhoto={() => dispatch({ kind: 'report_form_reset' })}
            onSend={(form) => {
              dispatch({ kind: 'report_sending' });
              client.send('print_report_send', { projectId: reportedEntry.projectId, hash: reportedEntry.hash, ...form });
            }}
            onClose={() => setReporting(undefined)}
            onGetNewVersion={() => client.send('check_for_updates', {})}
          />
        )}
      </>
    );
  }

  const projectActions: ProjectActions = {
    onOpen: (id) => client.send('open_project', { id }),
    onHistory: (projectId) => openHistory({ projectId }),
    onRename: (id, name) => client.send('rename_project', { id, name }),
    onDuplicate: (id) => client.send('duplicate_project', { id }),
    onExport: (id) => client.send('export_project', { id }),
    onDelete: (id) => client.send('delete_project', { id }),
  };

  // The whole page takes a dropped file, which opens as a new project. The
  // page sees a file's name and bytes, not where it came from. On macOS the
  // page never sees the drag; the app opens the file from its own folder
  // (HomeWebView.cpp).
  const openDropped = (event: DragEvent) => {
    const files = Array.from(event.dataTransfer.files ?? []);
    event.preventDefault();
    if (files.length === 0) return;
    Promise.all(files.map((file) => readAsDataUrl(file).then((dataBase64) => ({ name: file.name, dataBase64 }))))
      .then((read) => client.send('open_dropped_files', { files: read }))
      .catch(() => {
        // A file the browser could not read opens nothing.
      });
  };

  // Every file opens as a new project, so Open… is the primary action; a
  // blank project, built up part by part, is the quiet choice beside it.
  const newProject = (
    <button type="button" className="button-secondary button-secondary-small" onClick={() => client.send('new_project', {})}>
      <PlusGlyph />
      <Trans>New</Trans>
    </button>
  );
  const openFile = (
    <button type="button" className="button-primary" onClick={() => client.send('open_file', {})}>
      <UploadGlyph />
      <Trans>Open…</Trans>
    </button>
  );

  // Nothing saved yet: the gallery is one drop target that carries the two
  // actions itself, so the header has none and Open… stays the only primary.
  const firstRun = !state.projectsProblem && !state.projectsLoading && state.projects.length === 0;
  const firstPrinter = state.printers[0]?.name;
  // Without an agent nobody asks what the part is for.
  const agentReady = state.onboarding?.agentConfigured ?? true;
  // "STL, 3MF, … or ZIP."
  const formats = FORMATS.slice(0, -1).join(', ');
  const lastFormat = FORMATS[FORMATS.length - 1];
  const whatNext = agentReady
    ? firstPrinter ? t`JusPrin asks what the part is for, then plans the print for your ${firstPrinter}.`
      : t`JusPrin asks what the part is for, then plans the print.`
    : firstPrinter ? t`JusPrin slices it for your ${firstPrinter}.` : t`JusPrin slices it.`;
  const typed = query.trim();

  return (
    <div className="app" onDragOver={(event) => event.preventDefault()} onDrop={openDropped}>
      <header className="home-header">
        <Lockup appearance={state.appearance} className="home-header-lockup" />
        <button type="button" className="preferences-button" aria-label={t`Preferences`} title={t`Preferences (Ctrl+,)`}
          onClick={() => client.send('open_preferences', {})}>
          <SettingsGlyph />
        </button>
      </header>
      <div className="home-body">
        <main className="gallery">
          <header className="gallery-header">
            <span className="gallery-title">
              <span className="section-label"><Trans>Projects</Trans></span>
              {!state.projectsProblem && !state.projectsLoading && <span className="section-count">{state.projects.length}</span>}
            </span>
            {!firstRun && (
              <div className="gallery-actions">
                <button type="button" className="history-header-link" onClick={() => openHistory()}>
                  <HistoryGlyph />
                  <Trans>Print history</Trans>
                </button>
                {searchable && (
                  <>
                    <label className="gallery-search">
                      <SearchGlyph />
                      <input
                        type="search"
                        placeholder={t`Search projects`}
                        aria-label={t`Search projects`}
                        value={query}
                        onChange={(event) => setQuery(event.target.value)}
                      />
                    </label>
                    <span className="gallery-sort">
                      <select aria-label={t`Sort projects`} value={sort} onChange={(event) => setSort(event.target.value as SortOrder)}>
                        <option value="recent">{t({ message: 'Recent', comment: 'Sort order: the most recently saved first' })}</option>
                        <option value="name">{t({ message: 'Name', comment: 'Sort order: by name' })}</option>
                      </select>
                      <ChevronDownGlyph />
                    </span>
                    <span className="gallery-divider" aria-hidden="true" />
                  </>
                )}
                {newProject}
                {openFile}
              </div>
            )}
          </header>
          {state.projectsProblem ? (
            <p className="empty" role="alert">{state.projectsProblem}</p>
          ) : firstRun ? (
            <section className="first-run">
              <UploadGlyph large />
              <div className="first-run-text">
                <h2><Trans>Drop a model or project to start</Trans></h2>
                <p>
                  {t({ message: `${formats} or ${lastFormat}.`, comment: 'The file formats Home opens: STL, 3MF, STEP, OBJ, AMF, SVG or ZIP.' })}{' '}
                  {whatNext}
                </p>
              </div>
              <div className="first-run-actions">
                {newProject}
                {openFile}
              </div>
              <p className="first-run-hint"><Trans>Your projects will appear here, most recent first.</Trans></p>
            </section>
          ) : (
            <>
              <div className="project-grid">
                {/* The whole page takes a drop; this tile is where it says so. */}
                <button type="button" className="drop-tile" onClick={() => client.send('open_file', {})}>
                  <UploadGlyph large />
                  <span className="drop-tile-title"><Trans>Drop a model or project here</Trans></span>
                  <span className="drop-tile-formats">{FORMATS.join(' · ')}</span>
                </button>
                {shown.map((project) => (
                  <ProjectCard
                    key={project.id}
                    project={project}
                    actions={projectActions}
                    highlighted={state.highlightProject === project.id}
                  />
                ))}
              </div>
              {state.projectsLoading && <p className="empty projects-loading" role="status"><Trans>Loading projects…</Trans></p>}
              {shown.length === 0 && !state.projectsLoading && <p className="empty"><Trans>No projects match “{typed}”.</Trans></p>}
            </>
          )}
        </main>
        <aside className="printer-column">
          {state.update && (
            <UpdateCard update={state.update} actions={{
              onNotes: () => client.send('update_notes', {}),
              onOpenPage: () => client.send('update_open_page', {}),
              onRemindLater: () => client.send('update_remind_later', {}),
              onSkip: (version) => client.send('update_skip', { version }),
            }} />
          )}
          {state.onboarding && (
            <AgentGroup onboarding={state.onboarding} onAction={onboardingAction} setupHidden={Boolean(state.agentSetupHidden)}
              onHideSetup={() => {
                dispatch({ kind: 'agent_setup_hidden' });
                client.send('agent_setup_dismiss', {});
              }}
              onOpenPreferences={() => client.send('open_preferences', {})} />
          )}
          <span className="section-label"><Trans>Printers</Trans></span>
          {state.printerError && (
            <p className="printer-error" role="alert">
              {state.printerError.message}
            </p>
          )}
          {state.printers.map((printer) => (
            <PrinterCard
              key={printer.id}
              printer={printer}
              otherNames={state.printers.filter((other) => other.id !== printer.id).map((other) => other.name)}
              actions={printerActions}
              onLaunchMonitor={(id) => client.send('launch_monitor', { id })}
              onHistory={(printerId) => openHistory({ printerId })}
              highlighted={state.highlightPrinter === printer.name}
            />
          ))}
          <button type="button" className="add-printer" onClick={() => client.send('add_printer', {})}>
            <Trans>+ Add printer</Trans>
          </button>
        </aside>
      </div>
      {state.confirmation && (
        <ConfirmDialog
          question={state.confirmation}
          onAnswer={(confirmed) => {
            client.send('confirm_answer', { requestId: state.confirmation!.requestId, confirmed });
            dispatch({ kind: 'confirmation_answered' });
          }}
        />
      )}
    </div>
  );
}
