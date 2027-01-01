// Deterministic interaction tests: a scripted mock host plays the native side
// of the bridge while the real page runs in jsdom.

import { describe, expect, it, vi } from 'vitest';
import { act, fireEvent, render, screen, waitFor, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { App } from './App';
import { Envelope, HistoryEntry, OnboardingState, PrinterInfo, ProjectInfo, PROTOCOL_NAME, PROTOCOL_VERSION, StatePayload } from './bridge/protocol';

class MockHost {
  received: Envelope[] = [];

  transport = {
    post: (json: string) => {
      this.received.push(JSON.parse(json));
    },
  };

  deliver(type: string, payload: unknown): void {
    const envelope: Envelope = {
      protocol: PROTOCOL_NAME,
      version: PROTOCOL_VERSION,
      id: `h-${this.received.length}-${type}`,
      type,
      payload,
    };
    act(() => {
      window.__jusprinBridge!.deliver(envelope);
    });
  }

  lastOfType(type: string): Envelope | undefined {
    return [...this.received].reverse().find((e) => e.type === type);
  }

  ofType(type: string): Envelope[] {
    return this.received.filter((e) => e.type === type);
  }

  messages(): Envelope[] {
    return this.received;
  }

  clear(): void {
    this.received = [];
  }
}

function project(overrides: Partial<ProjectInfo> = {}): ProjectInfo {
  return {
    id: 'p1',
    name: 'Garage bracket',
    path: 'C:/projects/garage.3mf',
    status: { kind: 'sent', text: 'Sent Oct 20 · X1 Carbon · PLA' },
    ...overrides,
  };
}

function printer(overrides: Partial<PrinterInfo> = {}): PrinterInfo {
  return {
    id: 'x1',
    name: 'X1 Carbon',
    kind: 'named',
    canOpenSettings: true,
    canRename: true,
    canRemove: true,
    status: 'printing',
    job: 'Cable clips',
    progressPercent: 43,
    secondsLeft: 7200,
    connectionLabel: 'LAN',
    modelText: 'X1 Carbon · 0.4 mm',
    spools: [
      { material: 'PLA', colour: '#9A9A9A' },
      { material: 'PLA', colour: '#C8202D' },
      { material: 'PLA', colour: '#FFFFFF' },
      { material: 'PLA', colour: '#000000' },
    ],
    action: 'monitor',
    ...overrides,
  };
}

function onboarding(overrides: Partial<OnboardingState> = {}): OnboardingState {
  return {
    visible: false,
    step: 'hidden',
    printersScreen: 'add_printer',
    signIn: 'idle',
    email: null,
    signInError: '',
    accountEmail: '',
    agentConfigured: true,
    agentKeyProvider: '',
    printerImport: { app: '', source: '', printers: [], selected: '', filamentCount: 0, settingsCount: 0, result: null },
    wayProblem: '',
    printerForm: null,
    agentCard: 'none',
    account: null,
    ...overrides,
  };
}

function emailStep(overrides: Partial<NonNullable<OnboardingState['email']>> = {}): OnboardingState['email'] {
  return { step: 'code', email: 'alex@example.com', busy: false, refusal: '', codeResent: false, ...overrides };
}

// An account fresh from signing in: the first month's credits, untouched.
function account(credits: number): OnboardingState['account'] {
  return {
    credits: { total: credits, lots: [{ kind: 'signup', credits, granted: credits, expires_at: '2099-12-02T12:00:00Z' }] },
    plan: null,
    v1_subscription: null,
  } as unknown as OnboardingState['account'];
}

function state(overrides: Partial<StatePayload> = {}): StatePayload {
  return { appearance: 'light', projects: [project()], printers: [printer()], onboarding: onboarding(), ...overrides };
}

function start(): MockHost {
  const host = new MockHost();
  render(<App getTransport={() => host.transport} />);
  host.deliver('hello_ack', { protocolVersion: PROTOCOL_VERSION });
  return host;
}

describe('Home', () => {
  it('opens with a hello carrying the page protocol version', () => {
    const host = new MockHost();
    render(<App getTransport={() => host.transport} />);
    const hello = host.lastOfType('hello');
    expect(hello).toBeDefined();
    expect((hello!.payload as { protocolVersions: number[] }).protocolVersions).toEqual([PROTOCOL_VERSION]);
  });

  it('says the projects could not be read rather than showing an empty gallery', () => {
    const host = start();
    host.deliver('state', state({ projects: [], projectsProblem: "Your projects couldn't be loaded." }));
    expect(screen.getByRole('alert')).toHaveTextContent("Your projects couldn't be loaded.");
    expect(screen.queryByText('Drop a model or project to start')).not.toBeInTheDocument();
    host.deliver('state', state());
    expect(screen.queryByRole('alert')).not.toBeInTheDocument();
    expect(screen.getByText('Garage bracket')).toBeInTheDocument();
  });

  it('says the projects are loading rather than showing an empty gallery', () => {
    const host = start();
    host.deliver('state', state({ projects: [], projectsLoading: true }));
    expect(screen.getByRole('status')).toHaveTextContent('Loading projects…');
    expect(screen.queryByText('Drop a model or project to start')).not.toBeInTheDocument();
    expect(screen.queryByText(/No projects match/)).not.toBeInTheDocument();
    // Opening a file does not wait for them.
    fireEvent.click(screen.getByRole('button', { name: 'Open…' }));
    expect(host.lastOfType('open_file')).toBeDefined();
    host.deliver('state', state());
    expect(screen.queryByRole('status')).not.toBeInTheDocument();
    expect(screen.getByText('Garage bracket')).toBeInTheDocument();
  });

  it('waits for the host rather than showing an empty gallery', () => {
    const host = new MockHost();
    render(<App getTransport={() => host.transport} />);
    expect(screen.getByText('Connecting…')).toBeInTheDocument();
    expect(screen.queryByText('Drop a model or project to start')).not.toBeInTheDocument();
    host.deliver('hello_ack', {});
    host.deliver('state', state({ projects: [], printers: [] }));
    expect(screen.getByText('Drop a model or project to start')).toBeInTheDocument();
  });

  it('renders a card per project and opens the one that is clicked', async () => {
    const host = start();
    host.deliver('state', state({ projects: [project(), project({ id: 'p2', name: 'Phone stand' })] }));
    expect(screen.getByText('Garage bracket')).toBeInTheDocument();
    await userEvent.click(screen.getByText('Phone stand'));
    expect(host.lastOfType('open_project')!.payload).toEqual({ id: 'p2' });
  });

  // Only a printing project is tinted and dotted; an idle one takes the plain
  // line, or the two states become indistinguishable.
  it('marks only a printing project', () => {
    const host = start();
    host.deliver(
      'state',
      state({
        projects: [
          project(),
          project({
            id: 'p2',
            name: 'Vent grille',
            path: 'C:/projects/vent.3mf',
            status: { kind: 'printing', text: 'Printing on X1 Carbon' },
          }),
        ],
      }),
    );
    const idle = screen.getByText('Garage bracket').closest<HTMLElement>('.project-card')!;
    const printing = screen.getByText('Vent grille').closest<HTMLElement>('.project-card')!;
    expect(idle.className).not.toContain('printing');
    expect(idle).not.toHaveAttribute('title');
    expect(printing.className).toContain('printing');
    expect(within(printing).getByText('Printing on X1 Carbon')).toBeInTheDocument();
    expect(printing.querySelectorAll('.status-dot.printing')).toHaveLength(1);
    expect(idle.querySelectorAll('.status-dot')).toHaveLength(0);
  });

  it('fits a thumbnail whole and keeps the frame when there is none', () => {
    const host = start();
    host.deliver(
      'state',
      state({
        projects: [
          project({ thumbnailUrl: 'file:///thumbs/garage.png' }),
          project({ id: 'p2', name: 'No render' }),
        ],
      }),
    );
    // The image is decorative: the card is titled by its name, so the thumbnail
    // carries an empty alt and is found by selector rather than by role.
    expect(document.querySelector('.project-thumbnail img')).toHaveAttribute('src', 'file:///thumbs/garage.png');
    const bare = screen.getByText('No render').closest('button')!;
    expect(bare.querySelectorAll('.project-thumbnail')).toHaveLength(1);
  });

  it('shows a printing printer with its job and a never-connected one with Connect…', async () => {
    const host = start();
    const never = printer({
      id: 'mk4',
      name: 'Prusa MK4',
      status: 'not_connected',
      job: undefined,
      progressPercent: undefined,
      secondsLeft: undefined,
      connectionLabel: undefined,
      message: undefined,
      noConnection: true,
      modelText: 'MK4 · 0.4 mm',
      spools: [],
      action: 'connect',
    });
    host.deliver('state', state({ printers: [printer(), never] }));
    const printing = screen.getByText('X1 Carbon').closest('.printer-card') as HTMLElement;
    expect(within(printing).getByText('· 43% · 2h 0m left', { exact: false })).toBeInTheDocument();
    expect(within(printing).getByText('Cable clips')).toBeInTheDocument();
    expect(within(printing).getByRole('progressbar')).toHaveAttribute('aria-valuenow', '43');
    expect(within(printing).getByText('LAN · X1 Carbon · 0.4 mm')).toBeInTheDocument();
    const idle = screen.getByText('Prusa MK4').closest('.printer-card') as HTMLElement;
    // No status word for a printer never connected: what connecting is for, beside Connect.
    expect(within(idle).queryByText('Not connected')).toBeNull();
    expect(idle.querySelector('.printer-status')).toBeNull();
    expect(within(idle).getByText('Connect it to send prints straight from JusPrin')).toBeInTheDocument();
    await userEvent.click(within(idle).getByRole('button', { name: 'Connect…' }));
    expect(host.lastOfType('connect_printer')!.payload).toEqual({ id: 'mk4' });
  });

  it('draws one bordered swatch per spool', () => {
    const host = start();
    host.deliver('state', state());
    const swatches = document.querySelectorAll('.spool-swatch');
    expect(swatches).toHaveLength(4);
    expect((swatches[3] as HTMLElement).style.background).toBe('rgb(0, 0, 0)');
  });

  it('sends the shell the actions it owns', async () => {
    const host = start();
    host.deliver('state', state());
    await userEvent.click(screen.getByText('Open…'));
    await userEvent.click(screen.getByText('New'));
    await userEvent.click(screen.getByText('Open printer window'));
    await userEvent.click(screen.getByText('+ Add printer'));
    expect(host.lastOfType('open_file')).toBeDefined();
    expect(host.lastOfType('new_project')).toBeDefined();
    expect(host.lastOfType('launch_monitor')!.payload).toEqual({ id: 'x1' });
    expect(host.lastOfType('add_printer')).toBeDefined();
  });

  // Open… is the one primary action; a blank project is the compact outlined
  // button beside it, so it never competes with Open.
  it('offers Open as the primary and New as the compact secondary', () => {
    const host = start();
    host.deliver('state', state());
    expect(screen.getByRole('button', { name: 'Open…' })).toHaveClass('button-primary');
    expect(screen.getByRole('button', { name: 'New' })).toHaveClass('button-secondary', 'button-secondary-small');
  });

  it('sends the files dropped anywhere on the page to be opened', async () => {
    const host = start();
    host.deliver('state', state({ projects: [] }));
    const model = new File(['solid cube'], 'cube.stl', { type: 'model/stl' });
    const page = document.querySelector('.app')!;
    fireEvent.dragOver(page, { dataTransfer: { files: [model] } });
    fireEvent.drop(screen.getByText('Drop a model or project to start'), { dataTransfer: { files: [model] } });
    await waitFor(() => expect(host.lastOfType('open_dropped_files')).toBeDefined());
    const payload = host.lastOfType('open_dropped_files')!.payload as { files: { name: string; dataBase64: string }[] };
    expect(payload.files).toHaveLength(1);
    expect(payload.files[0].name).toBe('cube.stl');
    expect(atob(payload.files[0].dataBase64.split(';base64,')[1])).toBe('solid cube');
  });

  // Board update-07: the card leads the right column while the host offers a
  // release, and each of its buttons is the host's to carry out.
  it('offers a new version at the top of the right column and sends its buttons to the host', async () => {
    const host = start();
    host.deliver('state', state());
    expect(screen.queryByRole('region', { name: 'New version' })).toBeNull();

    host.deliver('state', state({ update: { version: '2.0.1', running: '2.0.0' } }));
    const card = screen.getByRole('region', { name: 'New version' });
    expect(document.querySelector('.printer-column')!.firstElementChild).toBe(card);
    expect(within(card).getByRole('heading', { name: 'JusPrin 2.0.1 is available' })).toBeInTheDocument();
    expect(card).toHaveTextContent('You have version 2.0.0.');
    expect(within(card).getByRole('button', { name: 'Open download page' })).toHaveClass('button-primary');

    await userEvent.click(within(card).getByRole('button', { name: 'See what’s new' }));
    await userEvent.click(within(card).getByRole('button', { name: 'Open download page' }));
    await userEvent.click(within(card).getByRole('button', { name: 'Remind me tomorrow' }));
    await userEvent.click(within(card).getByRole('button', { name: 'Skip this version' }));
    expect(host.ofType('update_notes')).toHaveLength(1);
    expect(host.ofType('update_open_page')).toHaveLength(1);
    expect(host.ofType('update_remind_later')).toHaveLength(1);
    expect(host.lastOfType('update_skip')!.payload).toEqual({ version: '2.0.1' });

    // The host's next state without a release takes the card away.
    host.deliver('state', state());
    expect(screen.queryByRole('region', { name: 'New version' })).toBeNull();
  });

  it('opens Preferences from the gear and from Ctrl+,', async () => {
    const host = start();
    host.deliver('state', state());
    await userEvent.click(screen.getByRole('button', { name: 'Preferences' }));
    expect(host.received.filter((envelope) => envelope.type === 'open_preferences')).toHaveLength(1);
    await userEvent.keyboard('{Control>},{/Control}');
    expect(host.received.filter((envelope) => envelope.type === 'open_preferences')).toHaveLength(2);
  });

  it('offers connection and printer actions from each named card header', async () => {
    const host = start();
    host.deliver('state', state({ printers: [printer(), printer({ id: 'mk4', name: 'Prusa MK4', status: 'ready', job: undefined, progressPercent: undefined })] }));
    await userEvent.click(screen.getByRole('button', { name: 'Actions for Prusa MK4' }));
    const menu = screen.getByRole('menu');
      expect(within(menu).getAllByRole('menuitem').map((item) => item.textContent)).toEqual([
        'Connect…',
      'Printer settings…',
      'Ask AI about printer settings…',
      'Calibrate…',
      'Rename',
      'Remove printer…',
    ]);
    await userEvent.click(within(menu).getByText('Printer settings…'));
    expect(host.lastOfType('open_printer_settings')!.payload).toEqual({ id: 'mk4' });
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Actions for Prusa MK4' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Ask AI about printer settings…' }));
    expect(host.lastOfType('ask_about_printer_settings')!.payload).toEqual({ id: 'mk4' });
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();
  });

  it('starts a calibration on a named printer from its card header', async () => {
    const host = start();
    host.deliver('state', state({ printers: [printer({ id: 'mk4', name: 'Prusa MK4', status: 'ready', job: undefined, progressPercent: undefined })] }));
    await userEvent.click(screen.getByRole('button', { name: 'Actions for Prusa MK4' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Calibrate…' }));
    expect(host.lastOfType('calibrate_printer')!.payload).toEqual({ id: 'mk4' });
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();
  });

  // The question the host then asks on Home (board 3): the Confirmation
  // dialog, answered once with its request id.
  it("asks the host's question over Home and sends the answer back", async () => {
    const host = start();
    host.deliver('state', state({ printers: [printer({ id: 'mk4', name: 'Prusa MK4', status: 'ready', job: undefined, progressPercent: undefined })] }));
    host.deliver('confirm', {
      requestId: 'calibrate-2',
      title: 'Start a calibration test?',
      body: 'Backpack hook will be saved and closed. A new project opens with the test on Prusa MK4.',
      confirm: 'Start test',
      cancel: 'Cancel',
    });
    const dialog = screen.getByRole('dialog', { name: 'Start a calibration test?' });
    expect(dialog).toHaveTextContent('with the test on Prusa MK4');
    expect(within(dialog).getAllByRole('button').map((button) => button.textContent)).toEqual(['Cancel', 'Start test']);
    await userEvent.click(within(dialog).getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('confirm_answer')!.payload).toEqual({ requestId: 'calibrate-2', confirmed: false });
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
  });

  it('connects an existing saved printer without asking to add it again', async () => {
    const host = start();
    host.deliver('state', state({ printers: [printer({ status: 'not_connected', action: 'connect' })] }));
    await userEvent.click(screen.getByRole('button', { name: 'Actions for X1 Carbon' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Connect…' }));
    expect(host.lastOfType('connect_printer')!.payload).toEqual({ id: 'x1' });
    expect(host.lastOfType('add_printer')).toBeUndefined();
  });

  it('renames a named printer after checking the new name', async () => {
    const host = start();
    host.deliver('state', state({ printers: [printer(), printer({ id: 'mk4', name: 'Prusa MK4', status: 'ready', job: undefined, progressPercent: undefined })] }));
    await userEvent.click(screen.getByRole('button', { name: 'Actions for X1 Carbon' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Rename' }));
    const dialog = screen.getByRole('dialog', { name: 'Rename printer' });
    const input = within(dialog).getByLabelText('Printer name');
    expect(input).toHaveValue('X1 Carbon');

    await userEvent.clear(input);
    await userEvent.type(input, 'prusa mk4');
    expect(within(dialog).getByRole('alert')).toHaveTextContent('Another printer is already named');
    expect(within(dialog).getByRole('button', { name: 'Save' })).toBeDisabled();

    await userEvent.clear(input);
    await userEvent.type(input, 'Garage/X1');
    expect(within(dialog).getByRole('alert')).toHaveTextContent('can’t contain');

    await userEvent.clear(input);
    await userEvent.type(input, '  Garage X1C  {Enter}');
    expect(host.lastOfType('rename_printer')!.payload).toEqual({ id: 'x1', name: 'Garage X1C' });
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
  });

  it('removes a named printer only once the person confirms', async () => {
    const host = start();
    host.deliver('state', state());
    await userEvent.click(screen.getByRole('button', { name: 'Actions for X1 Carbon' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Remove printer…' }));
    const dialog = screen.getByRole('dialog', { name: 'Remove printer?' });
    await userEvent.click(within(dialog).getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('remove_printer')).toBeUndefined();

    await userEvent.click(screen.getByRole('button', { name: 'Actions for X1 Carbon' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Remove printer…' }));
    await userEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Remove' }));
    expect(host.lastOfType('remove_printer')!.payload).toEqual({ id: 'x1' });
  });

  // A device's name and binding are Orca's to change, in Orca's dialogs, so
  // the page asks nothing itself and never sends a name.
  it('hands a device rename and removal to the host, and disables what it cannot do', async () => {
    const host = start();
    const device = printer({ id: 'device:FAKE001', name: 'Lab P1S', kind: 'device', canOpenSettings: false });
    host.deliver('state', state({ printers: [device] }));
    await userEvent.click(screen.getByRole('button', { name: 'Actions for Lab P1S' }));
    expect(screen.getByRole('menuitem', { name: 'Printer settings…' })).toBeDisabled();
    expect(screen.getByRole('menuitem', { name: 'Ask AI about printer settings…' })).toBeDisabled();
    await userEvent.click(screen.getByRole('menuitem', { name: 'Rename' }));
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
    expect(host.lastOfType('rename_printer')!.payload).toEqual({ id: 'device:FAKE001' });

    await userEvent.click(screen.getByRole('button', { name: 'Actions for Lab P1S' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Remove printer…' }));
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
    expect(host.lastOfType('remove_printer')!.payload).toEqual({ id: 'device:FAKE001' });
  });

  it('gives a card with no available actions no menu button', () => {
    const host = start();
    const lan = printer({
      id: 'device:LAN001',
      name: 'Bench A1 mini',
      kind: 'device',
      canOpenSettings: false,
      canRename: false,
      canRemove: false,
    });
    host.deliver('state', state({ printers: [lan] }));
    expect(screen.getByText('Bench A1 mini')).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Actions for Bench A1 mini' })).not.toBeInTheDocument();
  });

  it('highlights a printer the conversation just added, for that one state', () => {
    const host = start();
    host.deliver('state', state({ highlightPrinter: 'X1 Carbon' }));
    expect(document.querySelectorAll('.printer-card')[0]).toHaveClass('printer-card-added');

    host.deliver('state', state());
    expect(document.querySelector('.printer-card-added')).toBeNull();
  });

  it('shows a refused printer action until the next one', async () => {
    const host = start();
    host.deliver('state', state());
    host.deliver('printer_error', { id: 'x1', message: 'That name is reserved. Choose another.' });
    host.deliver('state', state());
    expect(screen.getByRole('alert')).toHaveTextContent('That name is reserved. Choose another.');
    await userEvent.click(screen.getByRole('button', { name: 'Actions for X1 Carbon' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Printer settings…' }));
    expect(screen.queryByRole('alert')).not.toBeInTheDocument();
  });

  // The host pushes a fresh state while Home is on screen whenever a card
  // changes. Whatever the person has open on a card has to survive it.
  it('keeps an open card menu open while its printer changes state', async () => {
    const host = start();
    const idle = printer({ status: 'ready', job: undefined, progressPercent: undefined });
    host.deliver('state', state({ printers: [idle] }));
    await userEvent.click(screen.getByRole('button', { name: 'Actions for X1 Carbon' }));
    expect(screen.getByRole('menu')).toBeInTheDocument();

    host.deliver('state', state({ printers: [printer()] }));
    expect(screen.getByRole('progressbar')).toHaveAttribute('aria-valuenow', '43');
    expect(screen.getByRole('menu')).toBeInTheDocument();

    host.deliver('state', state({ printers: [printer({ status: 'not_connected', message: 'The printer stopped sending updates.' })] }));
    expect(screen.getByText('The printer stopped sending updates.')).toBeInTheDocument();
    expect(screen.getByRole('menu')).toBeInTheDocument();
  });

  it('keeps a rename in progress while its printer changes state', async () => {
    const host = start();
    host.deliver('state', state());
    await userEvent.click(screen.getByRole('button', { name: 'Actions for X1 Carbon' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Rename' }));
    const input = within(screen.getByRole('dialog', { name: 'Rename printer' })).getByLabelText('Printer name');
    await userEvent.clear(input);
    await userEvent.type(input, 'Garage');

    host.deliver('state', state({ printers: [printer({ progressPercent: 44 })] }));
    expect(screen.getByRole('dialog', { name: 'Rename printer' })).toBeInTheDocument();
    expect(input).toHaveValue('Garage');
  });

  it('follows the host into dark mode', () => {
    const host = start();
    host.deliver('state', state({ appearance: 'dark' }));
    expect(document.documentElement.dataset.appearance).toBe('dark');
    host.deliver('appearance', { appearance: 'light' });
    expect(document.documentElement.dataset.appearance).toBe('light');
  });
});

describe('first launch', () => {
  const welcome = (overrides: Partial<OnboardingState> = {}) =>
    state({ onboarding: onboarding({ visible: true, step: 'welcome', agentConfigured: false, ...overrides }) });

  it('offers the four doors on the welcome and sends each one', async () => {
    const host = start();
    host.deliver('state', welcome());

    expect(screen.getByRole('heading', { name: 'The AI slicer that helps you get better prints.' })).toBeInTheDocument();
    expect(screen.getByText('JusPrin’s AI specializes in 3D printing. It sets up your prints, explains your settings and fixes '
      + 'what goes wrong.')).toBeInTheDocument();
    expect(screen.getByText('Sign up to use AI, or skip it and just slice.')).toBeInTheDocument();
    expect(screen.getByText('Sign up and get 500 free credits')).toBeInTheDocument();
    expect(screen.getByText('Good for your first month: about 500 Standard or 100 Expert messages.')).toBeInTheDocument();
    expect(screen.getByText(/^After that, 50 free credits a month\. No card needed\./)).toHaveTextContent(
      'After that, 50 free credits a month. No card needed. See prices');
    // No plan is named before sign-up.
    expect(screen.queryByText(/Free · MCP server/)).toBeNull();
    // The own-account door is a card that says what it is and what it costs.
    const own = screen.getByRole('button', { name: /^Use your own AI account/ });
    expect(own).toHaveTextContent('Use your own AI accountYour API key, or Claude Code or Claude DesktopFree');
    // JusPrin 1's subscriber price is never mentioned.
    expect(screen.queryByText(/JusPrin (v)?1|original price/)).toBeNull();
    expect(screen.queryByText(/trial|\$/i)).toBeNull();
    // No Home header on the welcome: it fills the window.
    expect(screen.queryByRole('button', { name: 'Preferences' })).toBeNull();

    await userEvent.click(screen.getByRole('button', { name: 'Continue with Google' }));
    expect(host.lastOfType('onboarding_sign_in')).toBeDefined();
    await userEvent.click(screen.getByRole('button', { name: /^Use your own AI account/ }));
    expect(host.lastOfType('onboarding_open_preferences')!.payload).toEqual({ door: 'key' });
    await userEvent.click(screen.getByRole('button', { name: 'Just slice for now' }));
    expect(host.lastOfType('onboarding_leave_welcome')).toBeDefined();
    // The offer's prices open on the server, in the app's sheet.
    await userEvent.click(screen.getByRole('button', { name: 'See prices' }));
    expect(host.lastOfType('onboarding_see_prices')).toBeDefined();
  });

  it('waits on the browser with a way to open it again, to use email, or to cancel', async () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'browser' }));
    expect(screen.getByText('Finish in your browser.')).toBeInTheDocument();
    expect(screen.getByText('The app continues on its own once the browser is done.')).toBeInTheDocument();
    // Nothing can ask the server whether a loopback sign-in finished, so there is no "Check sign-in".
    expect(screen.queryByRole('button', { name: 'Check sign-in' })).toBeNull();
    // The other doors stay open, as boards 12b to 13b draw them.
    expect(screen.getByRole('button', { name: /^Use your own AI account/ })).toBeEnabled();
    await userEvent.click(screen.getByRole('button', { name: 'Open the browser again' }));
    expect(host.lastOfType('onboarding_sign_in_reopen')).toBeDefined();
    await userEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('onboarding_sign_in_cancel')).toBeDefined();

    host.clear();
    await userEvent.click(screen.getByRole('button', { name: 'Use an email code instead' }));
    expect(host.lastOfType('onboarding_sign_in_cancel')).toBeDefined();
    host.deliver('state', welcome());
    expect(screen.getByRole('textbox', { name: 'Email' })).toHaveFocus();

    host.deliver('state', welcome({ signInError: 'That sign-in expired. Try again.' }));
    expect(screen.getByRole('alert')).toHaveTextContent('That sign-in expired. Try again.');
    expect(screen.queryByRole('button', { name: 'Get the new version…' })).toBeNull();
  });

  it('offers the new version when the server refuses this release at sign-in', async () => {
    const host = start();
    const refusal = 'This version of JusPrin can no longer connect to JusPrin accounts. Get the new version to keep using your account.';
    host.deliver('state', welcome({ signInError: refusal, signInOutdated: true }));
    expect(screen.getByRole('alert')).toHaveTextContent(refusal);
    await userEvent.click(screen.getByRole('button', { name: 'Get the new version…' }));
    expect(host.lastOfType('check_for_updates')).toBeDefined();
  });

  it('closes the other doors only while the account is read', () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'checking' }));
    expect(screen.getByText('Signing you in…')).toBeInTheDocument();
    expect(screen.getByRole('button', { name: /^Use your own AI account/ })).toBeDisabled();
    expect(screen.getByRole('button', { name: 'Just slice for now' })).toBeDisabled();
  });

  it('sends the typed address, trimmed; Sign up free asks for the code with it, Sign in does not', async () => {
    const host = start();
    host.deliver('state', welcome());
    const send = screen.getByRole('button', { name: 'Sign up free' });
    expect(send).toBeDisabled();
    // Sign in with no address yet asks for one.
    await userEvent.click(screen.getByRole('button', { name: 'Sign in' }));
    expect(host.lastOfType('onboarding_sign_in_email')).toBeUndefined();
    expect(screen.getByRole('textbox', { name: 'Email' })).toHaveFocus();
    await userEvent.type(screen.getByRole('textbox', { name: 'Email' }), ' alex@example.com ');
    host.clear();
    await userEvent.click(send);
    expect(host.messages().map((message) => [message.type, message.payload])).toEqual([
      ['onboarding_sign_in_email', { email: 'alex@example.com' }], ['onboarding_sign_in_send_code', {}]]);
    host.clear();
    await userEvent.click(screen.getByRole('button', { name: 'Sign in' }));
    expect(host.messages().map((message) => message.type)).toEqual(['onboarding_sign_in_email']);
    expect(host.lastOfType('onboarding_sign_in_email')!.payload).toEqual({ email: 'alex@example.com' });
  });

  it('checks the address the way Sign up free does before Sign in sends it', async () => {
    const host = start();
    host.deliver('state', welcome());
    const address = screen.getByRole('textbox', { name: 'Email' }) as HTMLInputElement;
    await userEvent.type(address, 'alex.example.com');
    const invalid = vi.fn();
    address.addEventListener('invalid', invalid);
    host.clear();
    await userEvent.click(screen.getByRole('button', { name: 'Sign up free' }));
    await userEvent.click(screen.getByRole('button', { name: 'Sign in' }));
    // The browser says what is wrong with the address, in its own words, both times.
    expect(invalid).toHaveBeenCalledTimes(2);
    expect(host.messages()).toEqual([]);
  });

  it('shows the code on its way after Sign up free, never the step that asks how', async () => {
    const host = start();
    host.deliver('state', welcome());
    await userEvent.type(screen.getByRole('textbox', { name: 'Email' }), 'alex@example.com{Enter}');
    // The host answers the address before it answers the code request.
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose' }) }));
    expect(screen.getByText('Sending a code to alex@example.com…')).toBeInTheDocument();
    expect(screen.queryByText('We’ll email you a code.')).toBeNull();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose', busy: true }) }));
    expect(screen.getByText('Sending a code to alex@example.com…')).toBeInTheDocument();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep() }));
    expect(screen.getByText('Check your email.')).toBeInTheDocument();
    // A server that refuses to send one: the step that asks how, with why.
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose', refusal: 'too_many_codes' }) }));
    expect(screen.getByRole('alert')).toHaveTextContent('Too many codes were sent to this address.');
    expect(screen.getByRole('button', { name: 'Use a password instead' })).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('onboarding_sign_in_cancel')).toBeDefined();
  });

  it('says an address the server refuses is not complete, beside the address and Change email', async () => {
    const host = start();
    host.deliver('state', welcome());
    await userEvent.type(screen.getByRole('textbox', { name: 'Email' }), 'alex@gmail{Enter}');
    expect(host.lastOfType('onboarding_sign_in_send_code')).toBeDefined();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose', email: 'alex@gmail', refusal: 'incomplete_address' }) }));
    expect(screen.getByRole('alert')).toHaveTextContent('“alex@gmail” is not a complete email address. Check it, then try again.');
    expect(screen.getByText(/^alex@gmail\./)).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Change email' }));
    expect(host.lastOfType('onboarding_sign_in_cancel')).toBeDefined();
  });

  it('draws the door at rest as board 13a: Google, or, the address, the Terms', async () => {
    const host = start();
    host.deliver('state', welcome());
    expect(screen.getByRole('textbox', { name: 'Email' })).toHaveAttribute('placeholder', 'you@example.com');
    expect(screen.getByText('or')).toBeInTheDocument();
    expect(screen.queryByText(/same door/)).toBeNull();
    expect(screen.getByText(/Already have an account\?/)).toHaveTextContent('Already have an account? Sign in');
    expect(screen.queryByText(/Google opens your browser/)).toBeNull();
    expect(screen.getByText(/By continuing you agree to the/)).toHaveTextContent('By continuing you agree to the Terms and Privacy Policy.');
    await userEvent.click(screen.getByRole('button', { name: 'Terms' }));
    expect(host.lastOfType('onboarding_open_link')!.payload).toEqual({ link: 'terms' });
    await userEvent.click(screen.getByRole('button', { name: 'Privacy Policy' }));
    expect(host.lastOfType('onboarding_open_link')!.payload).toEqual({ link: 'privacy' });
  });

  it('takes the emailed code in six cells and sends it on the sixth digit', async () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep() }));
    expect(screen.getByText('Check your email.')).toBeInTheDocument();
    expect(screen.getByText('We sent a 6-digit code to alex@example.com.')).toBeInTheDocument();
    expect(screen.getByText('Type the code from the email. You can open it on your phone.')).toBeInTheDocument();
    const field = screen.getByRole('textbox', { name: 'Sign-in code' });
    expect(field).toHaveFocus();
    expect(document.querySelectorAll('.code-cell')).toHaveLength(6);

    await userEvent.type(field, '41a8-2');
    expect(field).toHaveValue('4182');
    expect([...document.querySelectorAll('.code-cell')].map((cell) => cell.textContent)).toEqual(['4', '1', '8', '2', '', '']);
    expect(host.lastOfType('onboarding_sign_in_code')).toBeUndefined();
    await userEvent.type(field, '03');
    expect(host.lastOfType('onboarding_sign_in_code')!.payload).toEqual({ code: '418203' });
    // A seventh digit is not taken, and nothing is sent twice.
    await userEvent.type(field, '9');
    expect(host.ofType('onboarding_sign_in_code')).toHaveLength(1);
  });

  it('fills every cell from a pasted code and sends it', async () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep() }));
    const field = screen.getByRole('textbox', { name: 'Sign-in code' });
    await userEvent.click(field);
    await userEvent.paste('Your code: 418 203');
    expect(field).toHaveValue('418203');
    expect(host.lastOfType('onboarding_sign_in_code')!.payload).toEqual({ code: '418203' });
  });

  it('says a wrong code is wrong and empties the cells', () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep() }));
    const field = screen.getByRole('textbox', { name: 'Sign-in code' });
    fireEvent.change(field, { target: { value: '000000' } });
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ busy: true }) }));
    expect(field).toBeDisabled();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ refusal: 'wrong_code' }) }));
    expect(screen.getByRole('alert')).toHaveTextContent('That code is wrong.');
    expect(field).toHaveValue('');
    expect(field).toHaveAttribute('aria-invalid', 'true');
    expect(document.querySelector('.code-field.refused')).not.toBeNull();
  });

  it('offers a new code for one that no longer works, as board 12c draws it', async () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep() }));
    fireEvent.change(screen.getByRole('textbox', { name: 'Sign-in code' }), { target: { value: '418203' } });
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ refusal: 'expired_code' }) }));
    expect(screen.getByRole('alert')).toHaveTextContent('That code no longer works. We can send a new one.');
    // The spent digits stay in their cells.
    expect(screen.getByRole('textbox', { name: 'Sign-in code' })).toHaveValue('418203');
    expect(screen.getAllByRole('button', { name: 'Send a new code' })).toHaveLength(1);
    await userEvent.click(screen.getByRole('button', { name: 'Send a new code' }));
    expect(host.lastOfType('onboarding_sign_in_send_code')).toBeDefined();

    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ codeResent: true }) }));
    expect(screen.getByText('We sent a new code to alex@example.com.')).toBeInTheDocument();
    expect(screen.getByRole('textbox', { name: 'Sign-in code' })).toHaveValue('');
    expect(screen.queryByRole('alert')).toBeNull();
  });

  it('gives the code step its links: a new code, change email, the browser, cancel', async () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep() }));
    await userEvent.click(screen.getByRole('button', { name: 'Send a new code' }));
    expect(host.lastOfType('onboarding_sign_in_send_code')).toBeDefined();
    await userEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('onboarding_sign_in_cancel')).toBeDefined();

    host.clear();
    await userEvent.click(screen.getByRole('button', { name: 'Sign in with Google instead' }));
    expect(host.messages().map((message) => message.type)).toEqual(['onboarding_sign_in_cancel', 'onboarding_sign_in']);
  });

  it('keeps the typed address for Change email', async () => {
    const host = start();
    host.deliver('state', welcome());
    await userEvent.type(screen.getByRole('textbox', { name: 'Email' }), 'alex@example.com');
    await userEvent.click(screen.getByRole('button', { name: 'Sign up free' }));
    host.deliver('state', welcome({ signIn: 'email', email: emailStep() }));
    await userEvent.click(screen.getByRole('button', { name: 'Change email' }));
    expect(host.lastOfType('onboarding_sign_in_cancel')).toBeDefined();
    host.deliver('state', welcome());
    const address = screen.getByRole('textbox', { name: 'Email' });
    expect(address).toHaveValue('alex@example.com');
    expect(address).toHaveFocus();
  });

  it('lets someone who signs in pick an emailed code or the password, sending nothing first', async () => {
    const host = start();
    host.deliver('state', welcome());
    await userEvent.type(screen.getByRole('textbox', { name: 'Email' }), 'alex@example.com');
    await userEvent.click(screen.getByRole('button', { name: 'Sign in' }));
    expect(host.lastOfType('onboarding_sign_in_email')!.payload).toEqual({ email: 'alex@example.com' });
    expect(host.lastOfType('onboarding_sign_in_send_code')).toBeUndefined();

    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose' }) }));
    expect(screen.getByText('We’ll email you a code.')).toBeInTheDocument();
    expect(screen.getByText(/^alex@example\.com\./)).toHaveTextContent('alex@example.com. Change email');
    expect(screen.queryByText(/New here\?/)).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Email me a 6-digit code' }));
    expect(host.lastOfType('onboarding_sign_in_send_code')).toBeDefined();

    // The password stays out of the way until asked for.
    expect(screen.queryByLabelText('Password')).toBeNull();
    expect(screen.queryByRole('button', { name: 'Forgot password' })).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Use a password instead' }));
    const signIn = screen.getByRole('button', { name: 'Sign in' });
    expect(signIn).toBeDisabled();
    await userEvent.type(screen.getByLabelText('Password'), 'correct horse{Enter}');
    expect(host.lastOfType('onboarding_sign_in_password')!.payload).toEqual({ password: 'correct horse' });
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose', busy: true }) }));
    expect(screen.getByRole('button', { name: 'Email me a 6-digit code' })).toBeDisabled();
    expect(screen.getByLabelText('Password')).toBeDisabled();

    await userEvent.click(screen.getByRole('button', { name: 'Forgot password' }));
    expect(host.lastOfType('onboarding_open_link')!.payload).toEqual({ link: 'reset_password' });
    await userEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('onboarding_sign_in_cancel')).toBeDefined();
  });

  it('puts each refusal of the choice next to what was refused', () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose', refusal: 'wrong_password' }) }));
    expect(screen.getByRole('alert')).toHaveTextContent('That password is wrong.');
    expect(screen.getByLabelText('Password')).toBeInTheDocument();
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose', refusal: 'too_many_tries' }) }));
    expect(screen.getByRole('alert')).toHaveTextContent('Too many tries. Wait a few minutes, or email me a code.');
    host.deliver('state', welcome({ signIn: 'email', email: emailStep({ step: 'choose', refusal: 'too_many_codes' }) }));
    // Under the code button.
    expect(screen.getByRole('alert')).toHaveTextContent('Too many codes were sent to this address. Try again in an hour.');
  });

  it('says who signed in, then moves on by itself', async () => {
    const host = start();
    host.deliver('state', welcome({ signIn: 'checking' }));
    host.deliver('state', welcome({ accountEmail: 'kim@example.com', account: account(500) }));
    expect(screen.getByRole('status')).toHaveTextContent(
      'You got 500 free credits for signing up, good until 2 December.Signed in as kim@example.com');
    expect(host.lastOfType('onboarding_leave_welcome')).toBeUndefined();
    // Nothing is left to choose once signed in.
    expect(screen.queryByText('Sign up to use AI, or skip it and just slice.')).toBeNull();
    expect(screen.queryByRole('button', { name: /^Use your own AI account/ })).toBeNull();
    expect(screen.queryByRole('button', { name: 'Just slice for now' })).toBeNull();
    await waitFor(() => expect(host.lastOfType('onboarding_leave_welcome')).toBeDefined(), { timeout: 3000 });
  });

  it('waits for Continue from someone who comes back already signed in', async () => {
    const host = start();
    host.deliver('state', welcome({ accountEmail: 'kim@example.com' }));
    expect(screen.getByRole('status')).toHaveTextContent('Signed in as kim@example.com');
    await new Promise((resolve) => setTimeout(resolve, 1700));
    expect(host.lastOfType('onboarding_leave_welcome')).toBeUndefined();
    // Only the credits card and Continue: the other doors and the line that offers them are gone.
    expect(screen.queryByText('Sign up to use AI, or skip it and just slice.')).toBeNull();
    expect(screen.queryByRole('button', { name: /^Use your own AI account/ })).toBeNull();
    expect(screen.queryByRole('button', { name: 'Just slice for now' })).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Continue' }));
    expect(host.lastOfType('onboarding_leave_welcome')).toBeDefined();
  });

  const skipNote = 'If you skip, files are sliced for a stand-in printer with a 250 mm bed, not for yours. Add your printer before you '
    + 'print anything. You can do that later on the home screen.';

  it('offers to bring the ticked OrcaSlicer printers, with Import, Skip for now, the other two ways and Back', async () => {
    const host = start();
    const screenState = () => state({ onboarding: onboarding({ visible: true, step: 'printers', printersScreen: 'orca_import',
      printerImport: { app: 'orcaslicer', source: '~/Library/Application Support/OrcaSlicer',
        printers: ['Bambu Lab P1S 0.4 nozzle', 'Prusa MK4'], selected: 'Bambu Lab P1S 0.4 nozzle', filamentCount: 14, settingsCount: 2,
        result: null } }) });
    host.deliver('state', screenState());
    expect(screen.getByRole('heading', { name: 'Bring your printers from OrcaSlicer?' })).toBeInTheDocument();
    const p1s = screen.getByRole('checkbox', { name: 'Bambu Lab P1S 0.4 nozzle' });
    const mk4 = screen.getByRole('checkbox', { name: 'Prusa MK4' });
    expect(p1s).toBeChecked();
    expect(mk4).toBeChecked();
    expect(screen.getByText('JusPrin copies these printers with their filaments and print settings. '
      + 'OrcaSlicer keeps its own copy.')).toBeInTheDocument();
    expect(screen.getByText('OrcaSlicer keeps these in ~/Library/Application Support/OrcaSlicer')).toBeInTheDocument();
    expect(screen.getByText('Also brings 14 filaments and 2 print settings.')).toBeInTheDocument();
    // The screen does not say which printer JusPrin starts with.
    expect(screen.queryByText(/JusPrin starts with/)).toBeNull();
    await userEvent.click(p1s);
    // With nothing ticked there is nothing to import.
    await userEvent.click(mk4);
    expect(screen.getByRole('button', { name: 'Import' })).toBeDisabled();
    await userEvent.click(mk4);

    // The import holds the app, so the step says so first and asks once
    // that has been painted; the host's next state ends it.
    await userEvent.click(screen.getByRole('button', { name: 'Import' }));
    expect(screen.getByRole('button', { name: 'Importing…' })).toBeDisabled();
    expect(screen.getByRole('button', { name: 'Skip for now' })).toBeDisabled();
    expect(screen.getByRole('button', { name: 'Choose my printer' })).toBeDisabled();
    expect(host.lastOfType('onboarding_import')).toBeUndefined();
    await waitFor(() => expect(host.lastOfType('onboarding_import')).toBeDefined());
    expect(host.lastOfType('onboarding_import')!.payload).toEqual({ app: 'orcaslicer', printers: ['Prusa MK4'] });
    host.deliver('state', screenState());
    expect(screen.getByRole('button', { name: 'Import' })).toBeEnabled();
    // The same list pushed again keeps the ticks.
    expect(screen.getByRole('checkbox', { name: 'Bambu Lab P1S 0.4 nozzle' })).not.toBeChecked();
    // Skip for now does what it does on the printer form, with the same note,
    // printers ticked or not.
    expect(screen.getByText(skipNote)).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Skip for now' }));
    expect(host.lastOfType('onboarding_assume_default')).toBeDefined();
    expect(host.lastOfType('onboarding_import')!.payload).toEqual({ app: 'orcaslicer', printers: ['Prusa MK4'] });
    // The other two ways: JusPrin 1's screen, and the printer form.
    expect(screen.getByText('Other ways:')).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Import from OrcaSlicer…' })).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Import from JusPrin 1…' }));
    expect(host.lastOfType('onboarding_way')!.payload).toEqual({ way: 'jusprin1' });
    await userEvent.click(screen.getByRole('button', { name: 'Choose my printer' }));
    expect(host.lastOfType('onboarding_way')!.payload).toEqual({ way: 'printer' });
    await userEvent.click(screen.getByRole('button', { name: 'Back' }));
    expect(host.lastOfType('onboarding_back')).toBeDefined();

    host.deliver('onboarding_error', { message: 'JusPrin couldn’t bring these printers. OrcaSlicer was not changed.' });
    expect(screen.getByRole('alert')).toHaveTextContent('OrcaSlicer was not changed');
  });

  it('offers to bring JusPrin 1’s printers in the same words, with Skip for now, and OrcaSlicer and the printer form as the other ways', async () => {
    const host = start();
    const screenState = (wayProblem = '') => state({ onboarding: onboarding({ visible: true, step: 'printers',
      printersScreen: 'v1_import', wayProblem, printerImport: { app: 'jusprin1', source: '~/Library/Application Support/JusPrin',
        printers: ['Bambu Lab P1S 0.4 nozzle', 'Prusa MK4'], selected: 'Bambu Lab P1S 0.4 nozzle', filamentCount: 3, settingsCount: 0,
        result: null } }) });
    host.deliver('state', screenState());
    expect(screen.getByRole('heading', { name: 'Bring your printers from JusPrin 1?' })).toBeInTheDocument();
    expect(screen.getByText(
      'JusPrin copies these printers with their filaments and print settings. JusPrin 1 keeps its own copy.'))
      .toBeInTheDocument();
    expect(screen.getByRole('list', { name: 'JusPrin 1 printers' })).toBeInTheDocument();
    expect(screen.getByText('Also brings 3 filaments.')).toBeInTheDocument();
    expect(screen.getByText('JusPrin 1 keeps these in ~/Library/Application Support/JusPrin')).toBeInTheDocument();
    expect(screen.queryByText(/OrcaSlicer/, { selector: 'h1, p' })).toBeNull();
    expect(screen.getByText(skipNote)).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Skip for now' }));
    expect(host.lastOfType('onboarding_assume_default')).toBeDefined();

    await userEvent.click(screen.getByRole('button', { name: 'Import' }));
    await waitFor(() => expect(host.lastOfType('onboarding_import')).toBeDefined());
    expect(host.lastOfType('onboarding_import')!.payload).toEqual({ app: 'jusprin1',
      printers: ['Bambu Lab P1S 0.4 nozzle', 'Prusa MK4'] });
    host.deliver('state', screenState());
    expect(screen.queryByRole('button', { name: 'Import from JusPrin 1…' })).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Import from OrcaSlicer…' }));
    expect(host.lastOfType('onboarding_way')!.payload).toEqual({ way: 'orcaslicer' });
    await userEvent.click(screen.getByRole('button', { name: 'Choose my printer' }));
    expect(host.lastOfType('onboarding_way')!.payload).toEqual({ way: 'printer' });

    // A folder picked for OrcaSlicer that holds none of its printers.
    const problem = 'JusPrin found no OrcaSlicer printers in that folder. If OrcaSlicer keeps its settings somewhere else, choose that folder.';
    host.deliver('state', screenState(problem));
    expect(screen.getByRole('alert')).toHaveTextContent(problem);
  });

  it('lists the printers the OrcaSlicer import brought, counts the rest, and keeps the failures behind Show details', async () => {
    const host = start();
    const orca = (result: OnboardingState['printerImport']['result'], app: 'orcaslicer' | 'jusprin1' = 'orcaslicer') =>
      state({ onboarding: onboarding({ visible: true, step: 'printers', printersScreen: 'import_result',
        printerImport: { app, source: '', printers: [], selected: '', filamentCount: 0, settingsCount: 0, result } }) });
    const missingBase = { kind: 'filament' as const, name: 'Silk Red', renamedTo: '', imported: false,
      reason: 'It’s based on Kingroon PLA Silk, which JusPrin doesn’t have. When you prepare a print, choose a similar filament instead.' };
    host.deliver('state', orca([
      { kind: 'printer', name: 'Bambu Lab P1S 0.4 nozzle', renamedTo: '', imported: true, reason: '' },
      { kind: 'printer', name: 'Prusa MK4', renamedTo: 'Prusa MK4 (Orca copy)', imported: true, reason: '' },
      { kind: 'filament', name: 'My PLA', renamedTo: '', imported: true, reason: '' },
      missingBase,
      { kind: 'filament', name: 'Broken PLA', renamedTo: '', imported: false,
        reason: 'JusPrin couldn’t read this file. To try again, choose Printer › Import printers from OrcaSlicer…' },
      { kind: 'process', name: '0.20mm Tuned', renamedTo: '', imported: true, reason: '' },
    ]));
    // The title stays, whatever failed; the box holds only the printers imported.
    expect(screen.getByRole('heading', { name: 'Imported from OrcaSlicer' })).toBeInTheDocument();
    expect(screen.queryByText(/OrcaSlicer’s own files/)).toBeNull();
    expect(within(screen.getByRole('list', { name: 'Imported' })).getAllByRole('listitem').map((row) => row.textContent))
      .toEqual(['Bambu Lab P1S 0.4 nozzleImported', 'Prusa MK4Imported as ‘Prusa MK4 (Orca copy)’']);
    expect(screen.getByText('Also imported: 1 filament (My PLA) and 1 print setting (0.20mm Tuned).')).toBeInTheDocument();
    expect(screen.getByText('2 filaments weren’t imported. They stay in OrcaSlicer.')).toBeInTheDocument();
    expect(screen.queryByText('Silk Red')).toBeNull();
    // Each failure says what to do, once asked for.
    await userEvent.click(screen.getByRole('button', { name: 'Show details' }));
    const line = (name: string) => screen.getByText(name).closest('li')!;
    expect(line('Silk Red')).toHaveTextContent(missingBase.reason);
    expect(line('Broken PLA')).toHaveTextContent('JusPrin couldn’t read this file. To try again, choose Printer › Import printers from OrcaSlicer…');
    // Trying again is Printer › Import printers from…, as the details say: Continue is the only other button.
    expect(screen.getAllByRole('button').map((button) => button.textContent)).toEqual(['Hide details', 'Continue']);
    await userEvent.click(screen.getByRole('button', { name: 'Continue' }));
    expect(host.lastOfType('onboarding_import_continue')).toBeDefined();

    // Everything imported: nothing to retry.
    host.deliver('state', orca([
      { kind: 'printer', name: 'Prusa MK4', renamedTo: '', imported: true, reason: '' },
      { kind: 'filament', name: 'My PLA', renamedTo: '', imported: true, reason: '' },
    ]));
    expect(screen.getByRole('heading', { name: 'Imported from OrcaSlicer' })).toBeInTheDocument();
    expect(screen.getByText('Also imported: 1 filament (My PLA).')).toBeInTheDocument();

    // JusPrin 1's import says it came from JusPrin 1.
    host.deliver('state', orca([{ kind: 'printer', name: 'Prusa MK4', renamedTo: '', imported: true, reason: '' }], 'jusprin1'));
    expect(screen.getByRole('heading', { name: 'Imported from JusPrin 1' })).toBeInTheDocument();
  });

  it('offers both imports as the other ways on the printer form, and says when a folder picked had no printers', async () => {
    const host = start();
    const screenState = (wayProblem = '') => state({ onboarding: onboarding({ visible: true, step: 'printers',
      printersScreen: 'add_printer', printerForm: null, wayProblem }) });
    host.deliver('state', screenState());
    expect(screen.getByText('Other ways:')).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Choose my printer' })).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Import from JusPrin 1…' }));
    expect(host.lastOfType('onboarding_way')!.payload).toEqual({ way: 'jusprin1' });
    await userEvent.click(screen.getByRole('button', { name: 'Import from OrcaSlicer…' }));
    expect(host.lastOfType('onboarding_way')!.payload).toEqual({ way: 'orcaslicer' });
    expect(screen.queryByRole('alert')).toBeNull();

    const problem = 'JusPrin found no JusPrin 1 printers in that folder. If JusPrin 1 keeps its settings somewhere else, choose that folder.';
    host.deliver('state', screenState(problem));
    expect(screen.getByRole('alert')).toHaveTextContent(problem);
  });

  it('asks which printer, then adds it with its profile’s plate and filament', async () => {
    const host = start();
    const form = (options?: object) => ({ catalog: [
      { id: 'c1', vendorId: 'v1', brand: 'Bambu Lab', model: 'A1 mini', nozzles: [0.2, 0.4, 0.6] },
      { id: 'c2', vendorId: 'v2', brand: 'Creality', model: 'Ender 3 V2', nozzles: [0.4] },
    ], nearby: [{ deviceId: 'SN1', name: 'A1 mini', catalogId: 'c1' }], error: '', loading: false, options,
    } as unknown as OnboardingState['printerForm']);
    const screenState = (printerForm: OnboardingState['printerForm'], overrides: Partial<OnboardingState> = {}) =>
      state({ onboarding: onboarding({ visible: true, step: 'printers', printersScreen: 'add_printer', printerForm,
        accountEmail: 'k+test@obico.io', account: { credits: { total: 120, lots: [] }, plan: null, v1_subscription: null,
          usage_30d: { credits: 0, days: [], activity: [] } },
        ...overrides }) });
    host.deliver('state', screenState(null));
    expect(screen.getByText('Reading the printer list…')).toBeInTheDocument();
    host.deliver('state', screenState(form()));
    expect(screen.getByRole('heading', { name: 'Which printer do you have?' })).toBeInTheDocument();
    expect(screen.getByText('JusPrin prepares every print to fit your printer’s bed and nozzle. You can add more printers later.'))
      .toBeInTheDocument();
    // What the welcome finished, above the headline.
    expect(screen.getByText('You have 120 credits.')).toBeInTheDocument();
    expect(screen.getByText('Signed in as k+test@obico.io')).toBeInTheDocument();
    expect(screen.queryByText(/Step 1 of/)).toBeNull();

    // The fields are the Agent page's, drawn in their own shadow root.
    const picker = document.querySelector('.onboarding-printer-picker')!;
    await waitFor(() => expect(picker.shadowRoot!.textContent).toContain('Brand'));
    const shadow = within(picker.shadowRoot as unknown as HTMLElement);
    expect(shadow.getByText('Can’t find your printer?')).toBeInTheDocument();
    const continueButton = screen.getByRole('button', { name: 'Continue' });
    expect(continueButton).toBeDisabled();
    // Until a printer is chosen, what skipping does.
    expect(screen.getByText(skipNote)).toBeInTheDocument();

    // The printer found on the network picks its model and the usual nozzle.
    await userEvent.click(shadow.getByRole('button', { name: /A1 mini · SN1/ }));
    await waitFor(() => expect(shadow.getByRole('radio', { name: '0.4 mm' })).toHaveAttribute('aria-checked', 'true'));
    expect(shadow.getByText('Most printers ship with 0.4 mm.')).toBeInTheDocument();
    expect(host.lastOfType('onboarding_printer_form')?.payload).toEqual({ action: 'form_options', catalogId: 'c1', nozzle: 0.4 });
    expect(continueButton).toBeDisabled();
    // While the app reads that printer's settings, the note under the nozzles says so.
    host.deliver('state', screenState({ ...form(), loading: true } as OnboardingState['printerForm']));
    await waitFor(() => expect(shadow.getByRole('status')).toHaveTextContent('Loading JusPrin’s settings for this printer…'));
    expect(shadow.queryByText('Most printers ship with 0.4 mm.')).toBeNull();

    host.deliver('state', screenState(form({ catalogId: 'c1', nozzle: 0.4, plates: [{ type: 1, label: 'Cool' }, { type: 2, label: 'Textured' }],
      defaultPlate: 2, filaments: [], others: [], own: [], suggested: [], defaultFilament: '', error: '' })));
    await waitFor(() => expect(screen.getByRole('button', { name: 'Continue' })).toBeEnabled());
    await userEvent.click(screen.getByRole('button', { name: 'Continue' }));
    // No filament: the profile's own is the default.
    expect(host.lastOfType('onboarding_printer_form')?.payload).toEqual(
      { action: 'form_finish', catalogId: 'c1', nozzle: 0.4, plate: 2, deviceId: 'SN1' });

    await userEvent.click(shadow.getByRole('button', { name: 'Ask AI' }));
    expect(host.lastOfType('onboarding_ask_agent')).toBeDefined();
    expect(screen.queryByText(skipNote)).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Skip for now' }));
    expect(host.lastOfType('onboarding_assume_default')).toBeDefined();
    await userEvent.click(screen.getByRole('button', { name: 'Back' }));
    expect(host.lastOfType('onboarding_back')).toBeDefined();

    // After Just slice for now: nothing finished to say, and no agent to ask.
    host.deliver('state', screenState(form(), { accountEmail: '', account: null }));
    await waitFor(() => expect(shadow.queryByText('Can’t find your printer?')).toBeNull());
    expect(screen.queryByText(/Signed in as/)).toBeNull();
    // A saved key: the agent can help, and the line names its provider.
    host.deliver('state', screenState(form(), { accountEmail: '', account: null, agentKeyProvider: 'Anthropic' }));
    expect(screen.getByText('AI uses your Anthropic key')).toBeInTheDocument();
    await waitFor(() => expect(shadow.getByText('Can’t find your printer?')).toBeInTheDocument());
  });

  it('opens the OrcaSlicer screen with what the welcome finished', () => {
    const host = start();
    host.deliver('state', state({ onboarding: onboarding({ visible: true, step: 'printers', printersScreen: 'orca_import',
      accountEmail: 'k+test@obico.io', account: { credits: { total: 1, lots: [] }, plan: null, v1_subscription: null,
        usage_30d: { credits: 0, days: [], activity: [] } },
      printerImport: { app: 'orcaslicer', source: '/o', printers: ['Bambu Lab A1 mini 0.4 nozzle'], selected: '',
        filamentCount: 0, settingsCount: 0, result: null } }) }));
    expect(screen.getByText('You have 1 credit.')).toBeInTheDocument();
    expect(screen.getByText('Signed in as k+test@obico.io')).toBeInTheDocument();
    // The import's result comes after it and does not say it again.
    host.deliver('state', state({ onboarding: onboarding({ visible: true, step: 'printers', printersScreen: 'import_result',
      accountEmail: 'k+test@obico.io', printerImport: { app: 'orcaslicer', source: '', printers: [], selected: '',
        filamentCount: 0, settingsCount: 0, result: [{ kind: 'printer', name: 'Bambu Lab A1 mini 0.4 nozzle', renamedTo: '', imported: true,
          reason: '' }] } }) }));
    expect(screen.queryByText(/Signed in as/)).toBeNull();
  });

  it('puts the three doors at the top of Home’s right column after Just slice', async () => {
    const host = start();
    host.deliver('state', state({ projects: [], printers: [printer({ name: 'Generic printer', noConnection: true,
      status: 'not_connected', action: 'connect', spools: [] })],
    onboarding: onboarding({ agentConfigured: false, agentCard: 'doors' }) }));
    const group = screen.getByRole('region', { name: 'AI' });
    expect(within(group).getByText('Set up AI')).toBeInTheDocument();
    expect(within(group).getByText('Get 500 free credits for JusPrin’s AI, which specializes in 3D printing.')).toBeInTheDocument();
    // The card keeps its own why-line: the welcome's offer is not repeated here.
    expect(within(group).queryByText(/After that, 50 free credits a month/)).toBeNull();
    expect(within(group).getByRole('button', { name: 'Sign up free' })).toBeInTheDocument();
    expect(within(group).getByRole('button', { name: 'Sign in' })).toBeInTheDocument();
    await userEvent.click(within(group).getByRole('button', { name: 'Continue with Google' }));
    expect(host.lastOfType('onboarding_sign_in')).toBeDefined();
    await userEvent.click(within(group).getByRole('button', { name: /^Use your own AI account/ }));
    expect(host.lastOfType('onboarding_open_preferences')!.payload).toEqual({ door: 'key' });
    // The printer Skip for now added is a printer like any other: named in
    // the drop target, with a card of its own beside + Add printer.
    expect(within(document.querySelector('.first-run') as HTMLElement)
      .getByText(/JusPrin slices it for your Generic printer\./)).toBeInTheDocument();
    const card = screen.getByText('Generic printer').closest('.printer-card')! as HTMLElement;
    expect(within(card).getByRole('button', { name: 'Connect…' })).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: '+ Add printer' }));
    expect(host.lastOfType('add_printer')).toBeDefined();
  });

  it('shows the account and its credits once after signing in', async () => {
    const host = start();
    host.deliver('state', state({ onboarding: onboarding({ agentCard: 'account', accountEmail: 'kim@example.com',
      account: account(500) }) }));
    const group = screen.getByRole('region', { name: 'AI' });
    expect(within(group).getByText('Signed in as kim@example.com')).toBeInTheDocument();
    expect(within(group).queryByText('Connected')).toBeNull();
    expect(within(group).getByText('500 credits left')).toBeInTheDocument();
    expect(within(group).getByText('Sign-up credits')).toBeInTheDocument();
    expect(within(group).getByText('500 of 500 left')).toBeInTheDocument();
    expect(within(group).queryByRole('button', { name: 'Dismiss' })).toBeNull();
    await userEvent.click(within(group).getByRole('button', { name: 'Hide' }));
    expect(host.lastOfType('agent_card_dismiss')).toBeDefined();
  });

  it('stops offering AI setup on Home once the person asks never to see it again', async () => {
    const host = start();
    host.deliver('state', state({ onboarding: onboarding({ agentConfigured: false, agentCard: 'doors' }) }));
    const group = screen.getByRole('region', { name: 'AI' });
    // The card is the group's only content: no "AI" heading over it.
    expect(within(group).queryByText('AI')).toBeNull();
    await userEvent.click(within(group).getByRole('button', { name: 'Don’t show again' }));
    expect(host.lastOfType('agent_setup_dismiss')).toBeDefined();
    // The host stops sending the card; until Home next comes on screen, a
    // line in its place says where AI setup is now.
    host.deliver('state', state({ onboarding: onboarding({ agentConfigured: false, agentCard: 'none' }) }));
    const hidden = screen.getByRole('region', { name: 'AI' });
    expect(hidden).toHaveTextContent(
      'AI setup won’t show here again. You can set it up later in Preferences, under the gear at the top right.');
    expect(within(hidden).queryByText('Set up AI')).toBeNull();
    await userEvent.click(within(hidden).getByRole('button', { name: 'Preferences' }));
    expect(host.lastOfType('open_preferences')).toBeDefined();
    host.deliver('screen', { screen: 'home' });
    expect(screen.queryByRole('region', { name: 'AI' })).toBeNull();
  });

  it('shows nothing about AI setup once AI is set up another way', () => {
    const host = start();
    host.deliver('state', state({ onboarding: onboarding({ agentConfigured: true, agentCard: 'none' }) }));
    expect(screen.queryByRole('region', { name: 'AI' })).toBeNull();
    expect(screen.queryByText(/AI setup won’t show/)).toBeNull();
  });
});

  it('offers Reconnect only on a printer that was connected before', async () => {
    const host = start();
    host.deliver('state', state({ printers: [printer({ status: 'not_connected', action: 'reconnect',
      message: 'The printer stopped sending updates.' })] }));
    expect(screen.getByText('Not connected')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Reconnect' }));
    expect(host.lastOfType('connect_printer')!.payload).toEqual({ id: 'x1' });
  });

// The Main Page boards on the JusPrin v2 canvas: main-home-light and
// main-home-first-run-light.
describe('Home gallery and rail', () => {
  const many = (count: number) =>
    Array.from({ length: count }, (_, index) => project({ id: `p${index}`, name: `Part ${String.fromCharCode(74 - index)}` }));

  // The shell hides its project header on Home, so the page draws its own.
  // Home is where every way back ends: the lockup alone, with no back control
  // and no page name.
  it('heads the page with the JusPrin lockup and Preferences', () => {
    const host = start();
    host.deliver('state', state());
    const header = document.querySelector('.home-header') as HTMLElement;
    expect(within(header).getByRole('img', { name: 'JusPrin' })).toHaveClass('home-header-lockup');
    expect(header.textContent).toBe('');
    expect(within(header).getByRole('button', { name: 'Preferences' })).toBeInTheDocument();
    expect(document.querySelector('.printer-column')!.querySelector('.preferences-button')).toBeNull();
  });

  it('starts with one drop target that carries both actions and names the printer', () => {
    const host = start();
    host.deliver('state', state({ projects: [], printers: [printer({ name: 'Bambu Lab A1', status: 'ready' })] }));
    const header = document.querySelector('.gallery-header') as HTMLElement;
    expect(within(header).getByText('0')).toBeInTheDocument();
    expect(within(header).queryByRole('button')).toBeNull();
    expect(screen.queryByRole('searchbox')).toBeNull();
    const panel = document.querySelector('.first-run') as HTMLElement;
    expect(within(panel).getByText(/then plans the print for your Bambu Lab A1\.$/)).toBeInTheDocument();
    expect(within(panel).getByRole('button', { name: 'Open…' })).toHaveClass('button-primary');
    expect(within(panel).getByRole('button', { name: 'New' })).toHaveClass('button-secondary');
    expect(within(panel).getByText('Your projects will appear here, most recent first.')).toBeInTheDocument();
    expect(document.querySelectorAll('.button-primary')).toHaveLength(1);
  });

  it('leaves the printer out of the first-run line when there is none', () => {
    const host = start();
    host.deliver('state', state({ projects: [], printers: [] }));
    expect(screen.getByText(/JusPrin asks what the part is for, then plans the print\.$/)).toBeInTheDocument();
  });

  it('leads the grid with a drop tile that opens the file dialog', async () => {
    const host = start();
    host.deliver('state', state());
    const grid = document.querySelector('.project-grid') as HTMLElement;
    expect(grid.firstElementChild).toHaveClass('drop-tile');
    expect(within(grid).getByText('STL · 3MF · STEP · OBJ · AMF · SVG · ZIP')).toBeInTheDocument();
    await userEvent.click(within(grid).getByText('Drop a model or project here'));
    expect(host.lastOfType('open_file')).toBeDefined();
  });

  it('opens a file dropped on the tile like one dropped anywhere else', async () => {
    const host = start();
    host.deliver('state', state());
    const model = new File(['solid cube'], 'cube.stl', { type: 'model/stl' });
    fireEvent.drop(screen.getByText('Drop a model or project here'), { dataTransfer: { files: [model] } });
    await waitFor(() => expect(host.lastOfType('open_dropped_files')).toBeDefined());
    expect(host.lastOfType('open_file')).toBeUndefined();
  });

  it('titles a card with when it was saved, over the host status line', () => {
    const host = start();
    const today = new Date();
    today.setHours(0, 1);
    host.deliver('state', state({
      projects: [
        project({ id: 'a', name: 'Vent grille', updatedAt: today.toISOString(), status: { kind: 'draft', text: 'Draft' } }),
        project({ id: 'b', name: 'Phone stand', status: { kind: 'unknown', text: '' } }),
        project({ id: 'c', name: 'Find my hollow', status: { kind: 'exported', text: 'G-code exported Nov 3 for Ender-3 V3 KE' } }),
      ],
    }));
    const [first, second, third] = [...document.querySelectorAll('.project-card')] as HTMLElement[];
    expect(within(first).getByText('Today')).toHaveClass('project-date');
    expect(within(first).getByText('Draft').closest('.project-status')).not.toBeNull();
    // No time and no line: neither is drawn empty.
    expect(second.querySelector('.project-date')).toBeNull();
    expect(second.querySelector('.project-status')).toBeNull();
    // An exported project says so, not "Draft", and is not marked as printing.
    expect(within(third).getByText('G-code exported Nov 3 for Ender-3 V3 KE').closest('.project-status')).not.toBeNull();
    expect(third).not.toHaveClass('printing');
  });

  it('offers search and sort only once the gallery is long', () => {
    const host = start();
    host.deliver('state', state({ projects: many(7) }));
    expect(screen.queryByRole('searchbox')).toBeNull();
    expect(screen.queryByRole('combobox', { name: 'Sort projects' })).toBeNull();
    host.deliver('state', state({ projects: many(8) }));
    expect(screen.getByRole('searchbox', { name: 'Search projects' })).toBeInTheDocument();
    expect(screen.getByRole('combobox', { name: 'Sort projects' })).toHaveValue('recent');
    expect(within(document.querySelector('.gallery-header') as HTMLElement).getByText('8')).toBeInTheDocument();
  });

  it('filters by name and sorts by name, keeping the host order for Recent', async () => {
    const host = start();
    host.deliver('state', state({ projects: many(8) }));
    const titles = () => [...document.querySelectorAll('.project-title')].map((title) => title.textContent);
    expect(titles()[0]).toBe('Part J');

    await userEvent.selectOptions(screen.getByRole('combobox', { name: 'Sort projects' }), 'name');
    expect(titles()[0]).toBe('Part C');
    expect(titles()[7]).toBe('Part J');

    await userEvent.type(screen.getByRole('searchbox'), 'part e');
    expect(titles()).toEqual(['Part E']);
    await userEvent.clear(screen.getByRole('searchbox'));
    await userEvent.type(screen.getByRole('searchbox'), 'gear');
    expect(titles()).toEqual([]);
    expect(screen.getByText('No projects match “gear”.')).toBeInTheDocument();
  });

  // No printer folds into a one-line chip: every card grows and shrinks
  // with its fields, so a ready printer is a short card, not a chip.
  it('shows every printer as its own card, whatever its status', () => {
    const host = start();
    const a1 = printer({
      id: 'a1',
      name: 'Bambu Lab A1',
      status: 'ready',
      job: undefined,
      progressPercent: undefined,
      spools: [{ material: 'PLA', colour: '#262626' }],
    });
    const offline = printer({ id: 'off', name: 'Garage X1', status: 'not_connected', action: 'reconnect' });
    host.deliver('state', state({ printers: [printer(), a1, offline] }));
    expect(document.querySelectorAll('.printer-card')).toHaveLength(3);
    expect(document.querySelector('.printer-chip')).toBeNull();
    const ready = screen.getByText('Bambu Lab A1').closest('.printer-card') as HTMLElement;
    expect(within(ready).getByText('Ready')).toBeInTheDocument();
    expect(within(ready).queryByRole('progressbar')).toBeNull();
    expect(within(ready).getByText('PLA')).toBeInTheDocument();
  });
});

// Boards history-01...05: one screen of every G-code that left a project, with
// the project and the printer as filters over it.
describe('Print history', () => {
  const today = new Date();
  const at = (hours: number, minutes = 0) =>
    new Date(today.getFullYear(), today.getMonth(), today.getDate(), hours, minutes).toISOString();

  function bracket(): HistoryEntry {
    return {
      projectId: 'p1',
      projectName: 'Garage bracket',
      hash: '4f9cb2e1aaaa',
      name: 'bracket-v3.gcode',
      plateName: 'Plate 1',
      createdAt: at(0, 2),
      printTimeSeconds: 9240,
      grams: 69,
      layers: 181,
      printer: 'Bambu X1C',
      material: 'Gray PETG',
      process: '0.20mm Strong',
      conversationId: 'chat-1',
      markerId: 'd-1',
      kept: true,
      printAgain: 'ready',
      printerIds: ['x1'],
      destinations: [
        { id: 'd-1', kind: 'export', at: at(0, 2), path: 'C:\\Users\\kj\\Desktop\\Prints\\bracket-v3.gcode', check: 'matches' },
        { id: 'd-2', kind: 'send', at: at(0, 4), printerName: 'Bambu X1C', printerId: 'x1', delivered: true, startRequested: true },
        { id: 'd-3', kind: 'export', at: at(0, 6), path: 'E:\\bracket-v3.gcode', check: 'changed' },
      ],
      prints: [{ id: 'p-1', printerName: 'Bambu X1C', printerId: 'x1', startedAt: at(0, 5), live: { percent: 38, remainingSeconds: 5700 } }],
    };
  }

  function vent(): HistoryEntry {
    return {
      projectId: 'p2',
      projectName: 'Vent grille',
      hash: 'c2d811afbbbb',
      name: 'vent-grille.gcode',
      plateName: 'Plate 1',
      createdAt: at(0, 1),
      kept: false,
      printAgain: 'not_kept',
      printerIds: [],
      destinations: [{ id: 'd-1', kind: 'export', at: at(0, 1), path: 'C:\\Users\\kj\\Desktop\\Prints\\vent-grille.gcode', check: 'missing' }],
      prints: [],
    };
  }

  function openFromHome(): MockHost {
    const host = start();
    host.deliver('state', state({ projects: [project(), project({ id: 'p2', name: 'Vent grille' })] }));
    fireEvent.click(screen.getByRole('button', { name: 'Print history' }));
    host.deliver('history', { entries: [bracket(), vent()] });
    return host;
  }

  it('opens unfiltered from the gallery header and asks for its entries', () => {
    const host = openFromHome();
    expect(host.lastOfType('history_request')).toBeDefined();
    expect(screen.getByText('Print history')).toBeInTheDocument();
    expect(screen.getByText('2 G-codes · 1 print · all projects, all printers')).toBeInTheDocument();
    expect(screen.getByText('TODAY')).toBeInTheDocument();
    // Each entry names its project while no project filter is on.
    expect(screen.getByRole('button', { name: 'Garage bracket' })).toBeInTheDocument();
  });

  it('draws an entry with its destinations and what the printer reported', () => {
    openFromHome();
    const entry = screen.getByRole('article', { name: 'bracket-v3.gcode' });
    expect(within(entry).queryByText(/4f9c/)).toBeNull();
    expect(within(entry).getByText('2h 34m · 69 g · 181 layers')).toBeInTheDocument();
    expect(within(entry).getByText(/Made with Bambu X1C · Gray PETG · 0.20mm Strong/)).toBeInTheDocument();
    expect(within(entry).getByText('Desktop / Prints · matches, checked just now')).toBeInTheDocument();
    expect(within(entry).getByText(/^Sent to Bambu X1C at /)).toBeInTheDocument();
    expect(within(entry).getByText('E: · changed outside JusPrin, checked just now').closest('li')).toHaveClass('greyed');
    expect(within(entry).getByText('Printing')).toBeInTheDocument();
    expect(within(entry).getByText(/38% · 1h 35m left/)).toBeInTheDocument();
  });

  // Decided 2026-10-27: there is no reliable way to know a print failed.
  it('draws no failure state anywhere', () => {
    const host = openFromHome();
    const stopped = { ...bracket(), prints: [{ id: 'p-1', printerName: 'Bambu X1C', printerId: 'x1', startedAt: at(0, 5) }] };
    host.deliver('history', { entries: [stopped] });
    expect(screen.queryByText(/fail|cancel|didn.t go well|discuss/i)).toBeNull();
  });

  // Decided 2026-11-06: no outcome words for a print nobody saw end.
  it('gives a print that stopped being watched no row of its own', () => {
    const host = openFromHome();
    const stopped = { ...bracket(), prints: [{ id: 'p-1', printerName: 'Bambu X1C', printerId: 'x1', startedAt: at(0, 5) }] };
    host.deliver('history', { entries: [stopped] });
    const entry = screen.getByRole('article', { name: 'bracket-v3.gcode' });
    expect(within(entry).queryByText(/Started|Printing|Finished/)).toBeNull();
    expect(within(entry).getByText(/^Sent to Bambu X1C at /)).toBeInTheDocument();
  });

  it('filters by a project, and widens again when the chip is removed', async () => {
    openFromHome();
    await userEvent.click(screen.getByRole('button', { name: 'Filter' }));
    await userEvent.click(screen.getByRole('menuitem', { name: 'Project: Vent grille' }));
    expect(screen.queryByRole('article', { name: 'bracket-v3.gcode' })).toBeNull();
    expect(screen.getByRole('article', { name: 'vent-grille.gcode' })).toBeInTheDocument();
    expect(screen.getByText('1 G-code · 0 prints')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Remove filter Project: Vent grille' }));
    expect(screen.getAllByRole('article')).toHaveLength(2);
  });

  it('opens filtered to a printer from its card', () => {
    const host = start();
    host.deliver('state', state({ printers: [printer({ history: { gcodes: 1, exports: 1, sends: 1, prints: 1, printingNow: 1 } })] }));
    fireEvent.click(screen.getByRole('button', { name: '1 print · 1 printing now' }));
    host.deliver('history', { entries: [bracket(), vent()] });
    expect(screen.getByText('Printer: X1 Carbon')).toBeInTheDocument();
    expect(screen.getAllByRole('article')).toHaveLength(1);
  });

  it('opens filtered to a project from its card line', () => {
    const host = start();
    host.deliver('state', state({ projects: [project({ history: { gcodes: 2, exports: 1, sends: 1, prints: 2, printingNow: 1 } })] }));
    fireEvent.click(screen.getByRole('button', { name: '2 prints · 1 printing now' }));
    host.deliver('history', { entries: [bracket(), vent()] });
    expect(screen.getByText('Project: Garage bracket')).toBeInTheDocument();
    // The project is in the chip, so the entry does not repeat it.
    expect(screen.queryByRole('button', { name: 'Garage bracket' })).toBeNull();
  });

  // Preferences is not this leaf's: the title bar's menu and Ctrl+, reach it
  // from here, and the page's own Ctrl+, stays.
  it('has no Preferences button, and Ctrl+, still opens Preferences', () => {
    const host = openFromHome();
    expect(screen.queryByRole('button', { name: 'Preferences' })).toBeNull();
    fireEvent.keyDown(window, { key: ',', ctrlKey: true });
    expect(host.lastOfType('open_preferences')).toBeDefined();
  });

  it('goes back to the gallery it was opened from', () => {
    const host = openFromHome();
    expect(screen.getByRole('button', { name: 'Back' })).toHaveAttribute('title', 'Back to Home');
    fireEvent.click(screen.getByRole('button', { name: 'Back' }));
    expect(screen.getByText('Projects')).toBeInTheDocument();
    expect(host.lastOfType('history_back')).toBeUndefined();
  });

  it('opens where the project asks, and gives Back to the project', () => {
    const host = start();
    host.deliver('state', state());
    host.deliver('screen', { screen: 'history', projectId: 'p1', focus: '4f9cb2e1aaaa', back: 'project' });
    host.deliver('history', { entries: [bracket(), vent()] });
    expect(screen.getByText('Project: Garage bracket')).toBeInTheDocument();
    expect(screen.getByRole('article', { name: 'bracket-v3.gcode' })).toHaveClass('focused');
    expect(screen.getByRole('button', { name: 'Back' })).toHaveAttribute('title', 'Back to the project');
    fireEvent.click(screen.getByRole('button', { name: 'Back' }));
    expect(host.lastOfType('history_back')).toBeDefined();
    // Home coming on screen again shows the gallery.
    host.deliver('screen', { screen: 'home' });
    expect(screen.getByText('Projects')).toBeInTheDocument();
  });

  it('says the projects could not be loaded instead of the list read before', () => {
    const host = openFromHome();
    host.deliver('state', state({ projects: [], projectsProblem: 'Your projects couldn’t be loaded. JusPrin will keep trying.' }));
    expect(screen.getByRole('alert')).toHaveTextContent('Your projects couldn’t be loaded. JusPrin will keep trying.');
    expect(screen.queryAllByRole('article')).toHaveLength(0);
    // The folder is readable again: the list the host sends next is shown.
    host.deliver('state', state());
    host.deliver('history', { entries: [bracket(), vent()] });
    expect(screen.queryByRole('alert')).toBeNull();
    expect(screen.getAllByRole('article')).toHaveLength(2);
  });

  it('asks again when the host state moves under it', () => {
    const host = openFromHome();
    const asked = host.received.filter((envelope) => envelope.type === 'history_request').length;
    host.deliver('state', state());
    expect(host.received.filter((envelope) => envelope.type === 'history_request')).toHaveLength(asked + 1);
  });

  it('exports a kept copy, writing a changed file’s new one beside it', () => {
    const host = openFromHome();
    const entry = screen.getByRole('article', { name: 'bracket-v3.gcode' });
    fireEvent.click(within(entry).getByRole('button', { name: 'Export…' }));
    expect(host.lastOfType('export_gcode')!.payload).toEqual({ projectId: 'p1', hash: '4f9cb2e1aaaa' });
    fireEvent.click(within(entry).getByRole('button', { name: 'Export again' }));
    expect(host.lastOfType('export_gcode')!.payload).toEqual({ projectId: 'p1', hash: '4f9cb2e1aaaa', beside: 'E:\\bracket-v3.gcode' });
  });

  it('says when the copy is gone instead of offering an export', () => {
    openFromHome();
    const entry = screen.getByRole('article', { name: 'vent-grille.gcode' });
    expect(within(entry).getByText('This G-code is no longer kept. Open the project and slice it to print it again.')).toBeInTheDocument();
    expect(within(entry).queryByRole('button', { name: /Export/ })).toBeNull();
  });

  // Print again sends the kept file through OrcaSlicer's own dialog; the page
  // only asks for it, by the record.
  it('prints a kept G-code again', () => {
    const host = openFromHome();
    const entry = screen.getByRole('article', { name: 'bracket-v3.gcode' });
    fireEvent.click(within(entry).getByRole('button', { name: 'Print again' }));
    expect(host.lastOfType('print_again')!.payload).toEqual({ projectId: 'p1', hash: '4f9cb2e1aaaa' });
  });

  it('offers no Print again for a G-code that cannot be sent as it was kept', () => {
    const host = openFromHome();
    host.deliver('history', {
      entries: [
        { ...bracket(), printAgain: 'not_for_this_printer' },
        { ...vent(), hash: 'c2d811afcccc', kept: true, printAgain: 'changed' },
      ],
    });
    expect(screen.queryByRole('button', { name: 'Print again' })).toBeNull();
    expect(screen.getByText('Not kept for this printer · slice again to print it')).toBeInTheDocument();
    // A kept file that no longer holds what was kept is said, never sent.
    expect(screen.getByRole('alert')).toHaveTextContent('Kept file changed on disk · slice again to print it');
  });

  it('says where a sent file went only when it was not started', () => {
    const host = openFromHome();
    const sent = (delivered: boolean, startRequested: boolean): HistoryEntry => ({ ...bracket(), prints: [],
      destinations: [{ id: 'd-2', kind: 'send', at: at(0, 4), printerName: 'Bambu X1C', printerId: 'x1', delivered, startRequested }] });
    host.deliver('history', { entries: [sent(true, true)] });
    let row = screen.getByText(/^Sent to Bambu X1C at /).closest('li')!;
    expect(row.querySelector('.history-row-detail')).toBeNull();
    host.deliver('history', { entries: [sent(true, false)] });
    row = screen.getByText(/^Sent to Bambu X1C at /).closest('li')!;
    expect(row).toHaveTextContent('The file is on the printer but was not started.');
    host.deliver('history', { entries: [sent(false, false)] });
    row = screen.getByText(/^Sent to Bambu X1C at /).closest('li')!;
    expect(row).toHaveTextContent('The printer hasn’t confirmed it got the file.');
  });

  it('opens the chat at the marker where the G-code went out', () => {
    const host = openFromHome();
    fireEvent.click(screen.getByRole('button', { name: 'Open in chat' }));
    expect(host.lastOfType('open_in_chat')!.payload).toEqual({ projectId: 'p1', conversationId: 'chat-1', markerId: 'd-1' });
  });

  it('searches by text', async () => {
    openFromHome();
    await userEvent.type(screen.getByRole('searchbox', { name: 'Search prints' }), 'vent');
    expect(screen.getAllByRole('article')).toHaveLength(1);
    expect(screen.getByRole('article', { name: 'vent-grille.gcode' })).toBeInTheDocument();
  });

  describe('print reports', () => {
    const LONG = 'The first layers went down well, then the left corner lifted at about layer forty and the rest of the wall leaned with it. '.repeat(2);
    const photo = { id: '1', name: 'bracket.jpg', sizeBytes: 2_400_000, thumbnail: 'data:image/png;base64,AA' };
    const offer = 'Share how it printed and get 25 credits';

    function openHistory(entries: HistoryEntry[], reportsOffered = true) {
      const host = start();
      host.deliver('state', state());
      fireEvent.click(screen.getByRole('button', { name: 'Print history' }));
      host.deliver('history', { entries, reportsOffered });
      return host;
    }

    function fillIn(host: MockHost) {
      fireEvent.click(screen.getByRole('button', { name: 'Choose a photo…' }));
      expect(host.lastOfType('print_report_choose_photo')).toBeDefined();
      host.deliver('print_report_photo', { photo });
      fireEvent.change(screen.getByRole('textbox', { name: /What happened/ }), { target: { value: LONG } });
      fireEvent.click(screen.getByRole('radio', { name: 'Partly' }));
    }

    const finished = (): HistoryEntry => ({
      ...bracket(),
      prints: [{ id: 'p-1', printerName: 'X1 Carbon', startedAt: at(0, 5), finishedAt: at(0, 9) }],
    });

    it('offers the report beside Print again and Export, but not while printing', () => {
      openHistory([finished(), { ...bracket(), hash: 'beef' }]);
      expect(screen.getAllByRole('button', { name: offer })).toHaveLength(1);
    });

    it('offers it on an entry that only went to a file', () => {
      openHistory([vent()]);
      expect(screen.getByRole('button', { name: offer })).toBeInTheDocument();
    });

    it('is not offered without the account', () => {
      openHistory([finished()], false);
      expect(screen.queryByRole('button', { name: offer })).toBeNull();
    });

    it('names the entry and holds Send until photo, text and answer are all there', () => {
      const host = openHistory([finished()]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      const form = within(screen.getByRole('dialog', { name: 'Tell us how it printed' }));
      expect(form.getByText(/→ X1 Carbon$/)).toBeInTheDocument();
      expect(form.getByText('To send this and get 25 credits, add a photo of the printed object, write what happened, and pick how it came out.')).toBeInTheDocument();
      const send = form.getByRole('button', { name: 'Send report' });
      expect(send).toBeDisabled();
      fireEvent.click(form.getByRole('button', { name: 'Choose a photo…' }));
      host.deliver('print_report_photo', { photo });
      expect(form.getByText('bracket.jpg')).toBeInTheDocument();
      expect(form.getByText('2.4 MB')).toBeInTheDocument();
      fireEvent.change(form.getByRole('textbox', { name: /What happened/ }), { target: { value: 'Too short.' } });
      expect(form.getByText('Write at least 200 characters (10 so far).')).toBeInTheDocument();
      fireEvent.click(form.getByRole('radio', { name: 'It didn’t work' }));
      expect(send).toBeDisabled();
      fireEvent.change(form.getByRole('textbox', { name: /What happened/ }), { target: { value: LONG } });
      expect(send).toBeEnabled();
      fireEvent.click(form.getByRole('button', { name: 'Remove' }));
      expect(send).toBeDisabled();
    });

    it('says a photo over the server\'s limit is too large when it is chosen, until a smaller one is', () => {
      const host = openHistory([finished()]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      const form = within(screen.getByRole('dialog', { name: 'Tell us how it printed' }));
      fireEvent.click(form.getByRole('button', { name: 'Choose a photo…' }));
      const tooLarge = 'That photo is larger than 20 MB. Choose a smaller photo, then send the report again.';
      host.deliver('print_report_photo', { problem: tooLarge });
      expect(form.getByRole('alert')).toHaveTextContent(tooLarge);
      expect(form.getByRole('button', { name: 'Choose a photo…' })).toBeInTheDocument();
      expect(form.getByRole('button', { name: 'Send report' })).toBeDisabled();
      host.deliver('print_report_photo', { photo });
      expect(form.queryByRole('alert')).toBeNull();
      expect(form.getByText('bracket.jpg')).toBeInTheDocument();
    });

    it('a cancelled file dialog keeps the photo already chosen', () => {
      const host = openHistory([finished()]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      fillIn(host);
      host.deliver('print_report_photo', {});
      expect(screen.getByText('bracket.jpg')).toBeInTheDocument();
    });

    it('sends the report and closes; the entry’s own row says it was sent', () => {
      const entry = finished();
      const host = openHistory([entry]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      fillIn(host);
      fireEvent.click(screen.getByRole('button', { name: 'Send report' }));
      expect(host.lastOfType('print_report_send')?.payload).toEqual({
        projectId: entry.projectId, hash: entry.hash, photoId: '1', text: LONG.trim(), outcome: 'partly' });
      expect(screen.getByRole('button', { name: 'Sending…' })).toBeDisabled();

      host.deliver('print_report_result', { hash: entry.hash, state: 'sent', credits: 25 });
      host.deliver('history', { entries: [{ ...entry, report: { sentAt: entry.createdAt, credits: 25 } }], reportsOffered: true });
      expect(screen.queryByRole('dialog')).toBeNull();
      expect(screen.getByText('Report sent')).toBeInTheDocument();
      expect(screen.getByText(/25 credits added$/)).toBeInTheDocument();
      expect(screen.queryByRole('button', { name: offer })).toBeNull();
    });

    it('keeps what was typed when sending fails', () => {
      const entry = finished();
      const host = openHistory([entry]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      fillIn(host);
      fireEvent.click(screen.getByRole('button', { name: 'Send report' }));
      host.deliver('print_report_result', { hash: entry.hash, state: 'failed', credits: 0 });
      expect(screen.getByRole('alert')).toHaveTextContent('The report couldn’t be sent.');
      expect(screen.getByRole('textbox', { name: /What happened/ })).toHaveValue(LONG);
      expect(screen.getByText('bracket.jpg')).toBeInTheDocument();
      expect(screen.getByRole('button', { name: 'Send report' })).toBeEnabled();
    });

    it('says the app\'s sentence for a refusal the person can act on, and keeps the form', () => {
      const entry = finished();
      const host = openHistory([entry]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      fillIn(host);
      fireEvent.click(screen.getByRole('button', { name: 'Send report' }));
      host.deliver('print_report_result', { hash: entry.hash, state: 'failed', credits: 0,
        message: 'Your JusPrin sign-in has ended. Sign in again in Preferences, then try again.' });
      expect(screen.getByRole('alert')).toHaveTextContent('Your JusPrin sign-in has ended. Sign in again in Preferences, then try again.');
      expect(screen.getByRole('alert')).not.toHaveTextContent('Check your connection');
      expect(screen.getByRole('textbox', { name: /What happened/ })).toHaveValue(LONG);
      expect(screen.getByRole('button', { name: 'Send report' })).toBeEnabled();
    });

    it('stops waiting, with no sentence of its own, when the answer was reported as unexpected', () => {
      const entry = finished();
      const host = openHistory([entry]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      fillIn(host);
      fireEvent.click(screen.getByRole('button', { name: 'Send report' }));
      host.deliver('print_report_result', { hash: entry.hash, state: 'unexpected', credits: 0 });
      expect(screen.getByRole('dialog')).toBeInTheDocument();
      expect(screen.queryByRole('alert')).toBeNull();
      expect(screen.getByRole('textbox', { name: /What happened/ })).toHaveValue(LONG);
      expect(screen.getByRole('button', { name: 'Send report' })).toBeEnabled();
    });

    it('says the server\'s words when it no longer serves this release', () => {
      const entry = finished();
      const host = openHistory([entry]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      fillIn(host);
      fireEvent.click(screen.getByRole('button', { name: 'Send report' }));
      host.deliver('print_report_result', { hash: entry.hash, state: 'failed', credits: 0,
        updateMessage: 'This version of JusPrin can no longer connect to JusPrin accounts. Get the new version to keep using your account.' });
      expect(screen.getByRole('alert')).toHaveTextContent(
        'This version of JusPrin can no longer connect to JusPrin accounts. Get the new version to keep using your account.');
      expect(screen.queryByRole('button', { name: 'Send report' })).toBeNull();
      fireEvent.click(screen.getByRole('button', { name: 'Get the new version…' }));
      expect(host.lastOfType('check_for_updates')).toBeTruthy();
    });

    it('treats a report sent before as sent', () => {
      const entry = finished();
      const host = openHistory([entry]);
      fireEvent.click(screen.getByRole('button', { name: offer }));
      fillIn(host);
      fireEvent.click(screen.getByRole('button', { name: 'Send report' }));
      host.deliver('print_report_result', { hash: entry.hash, state: 'already_sent', credits: 0 });
      expect(screen.queryByRole('dialog')).toBeNull();
    });

    it('asks on the project card, and the line opens that project’s history', () => {
      const host = start();
      host.deliver('state', state({ projects: [project({
        reportDue: true, history: { gcodes: 1, exports: 0, sends: 1, prints: 1, printingNow: 0, lastFinishedAt: '2026-11-01T15:00:00Z' } })] }));
      fireEvent.click(screen.getByRole('button', { name: offer }));
      host.deliver('history', { entries: [bracket(), vent()], reportsOffered: true });
      expect(screen.getByText('Project: Garage bracket')).toBeInTheDocument();
    });
  });
});

describe('the project card menu', () => {
  const sent = { gcodes: 1, exports: 0, sends: 1, prints: 1, printingNow: 0 };
  const button = (name = 'Garage bracket') => screen.getByRole('button', { name: `More actions for ${name}` });
  const rows = () => within(screen.getByRole('menu')).getAllByRole('menuitem').map((row) => row.textContent);

  it('opens from the button with the six rows and sends each one', async () => {
    const user = userEvent.setup();
    const host = start();
    host.deliver('state', state({ projects: [project({ history: sent })] }));

    await user.click(button());
    expect(rows()).toEqual(['Open', 'Rename', 'Duplicate', 'Export project 3MF…', 'Print history', 'Delete…']);
    await user.click(screen.getByRole('menuitem', { name: 'Duplicate' }));
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();
    expect(host.lastOfType('duplicate_project')!.payload).toEqual({ id: 'p1' });

    await user.click(button());
    await user.click(screen.getByRole('menuitem', { name: 'Export project 3MF…' }));
    expect(host.lastOfType('export_project')!.payload).toEqual({ id: 'p1' });

    await user.click(button());
    await user.click(screen.getByRole('menuitem', { name: 'Open' }));
    expect(host.ofType('open_project').map((message) => message.payload)).toEqual([{ id: 'p1' }]);

    await user.click(button());
    await user.click(screen.getByRole('menuitem', { name: 'Print history' }));
    expect(screen.getByTitle('Back to Home')).toBeInTheDocument();
  });

  it('opens the same menu at a right click, inside the window, without the web view’s own', () => {
    const host = start();
    host.deliver('state', state());
    const card = screen.getByText('Garage bracket');
    // fireEvent answers false when the page prevented the default.
    expect(fireEvent.contextMenu(card, { clientX: 300, clientY: 200 })).toBe(false);
    expect(screen.getByRole('menu')).toHaveStyle({ left: '300px', top: '200px' });
    expect(rows()).toHaveLength(6);

    fireEvent.contextMenu(card, { clientX: window.innerWidth, clientY: window.innerHeight });
    expect(screen.getByRole('menu')).toHaveStyle({ left: `${window.innerWidth - 8}px`, top: `${window.innerHeight - 8}px` });
    expect(host.ofType('open_project')).toHaveLength(0);
  });

  it('opens upwards from a right click low in the window, so the pointer is on no row', () => {
    const size = vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockReturnValue(new DOMRect(0, 0, 240, 250));
    try {
      const host = start();
      host.deliver('state', state());
      const low = window.innerHeight - 20;
      fireEvent.contextMenu(screen.getByText('Garage bracket'), { clientX: 300, clientY: low });
      expect(screen.getByRole('menu')).toHaveStyle({ left: '300px', top: `${low - 250}px` });
    } finally {
      size.mockRestore();
    }
  });

  it('closes on Escape, a click elsewhere and a scroll, and is walked with the arrows', async () => {
    const user = userEvent.setup();
    const host = start();
    host.deliver('state', state());

    await user.click(button());
    expect(screen.getByRole('menuitem', { name: 'Open' })).toHaveFocus();
    // Print history is greyed, so the row above Delete… is Export.
    await user.keyboard('{End}{ArrowUp}');
    expect(screen.getByRole('menuitem', { name: 'Export project 3MF…' })).toHaveFocus();
    await user.keyboard('{Escape}');
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();
    expect(button()).toHaveFocus();

    await user.click(button());
    await user.click(screen.getByText('Printers'));
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();

    await user.click(button());
    fireEvent.scroll(document.querySelector('.project-grid')!);
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();

    await user.click(button());
    await user.click(button());
    expect(screen.queryByRole('menu')).not.toBeInTheDocument();
  });

  it('greys out a history that is empty and a delete while it prints, and says why', async () => {
    const user = userEvent.setup();
    const host = start();
    host.deliver('state', state({ projects: [project({ status: { kind: 'printing', text: 'Printing on X1 Carbon · 43%' } })] }));
    await user.click(button());
    const history = screen.getByRole('menuitem', { name: /Print history/ });
    expect(history).toBeDisabled();
    expect(history).toHaveTextContent('None yet');
    const remove = screen.getByRole('menuitem', { name: /Delete…/ });
    expect(remove).toBeDisabled();
    expect(remove).toHaveTextContent('You can delete it after the print ends.');
  });

  it('renames with the name trimmed, and never to nothing', async () => {
    const user = userEvent.setup();
    const host = start();
    host.deliver('state', state());
    const rename = async () => {
      await user.click(button());
      await user.click(screen.getByRole('menuitem', { name: 'Rename' }));
      return screen.getByLabelText('Project name');
    };

    const field = await rename();
    expect(screen.getByRole('dialog', { name: 'Rename project' })).toBeInTheDocument();
    expect(field).toHaveValue('Garage bracket');
    expect(field).toHaveFocus();
    await user.clear(field);
    await user.type(field, '   ');
    expect(screen.getByRole('button', { name: 'Save' })).toBeDisabled();
    await user.keyboard('{Enter}');
    expect(host.ofType('rename_project')).toHaveLength(0);
    await user.clear(field);
    await user.type(field, '  Shelf: left/right  {Enter}');
    expect(host.lastOfType('rename_project')!.payload).toEqual({ id: 'p1', name: 'Shelf: left/right' });
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();

    // Saved unchanged, or left with Escape: nothing to do.
    await rename();
    await user.keyboard('{Enter}');
    await rename();
    await user.keyboard('x{Escape}');
    expect(host.ofType('rename_project')).toHaveLength(1);
    expect(button()).toHaveFocus();
  });

  it('asks before deleting, with Cancel first', async () => {
    const user = userEvent.setup();
    const host = start();
    const yesterday = new Date();
    yesterday.setDate(yesterday.getDate() - 1);
    host.deliver('state', state({ projects: [project({ updatedAt: yesterday.toISOString() })] }));
    const ask = async () => {
      await user.click(button());
      await user.click(screen.getByRole('menuitem', { name: 'Delete…' }));
      return screen.getByRole('dialog', { name: 'Delete project?' });
    };

    const question = await ask();
    expect(question).toHaveTextContent('Garage bracket');
    expect(question).toHaveTextContent('Last saved yesterday');
    expect(question).toHaveTextContent('Its chats, version history and print history are deleted too.');
    expect(within(question).getByRole('button', { name: 'Cancel' })).toHaveFocus();
    await user.keyboard('{Enter}');
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
    expect(host.ofType('delete_project')).toHaveLength(0);

    await user.click(within(await ask()).getByRole('button', { name: 'Delete' }));
    expect(host.lastOfType('delete_project')!.payload).toEqual({ id: 'p1' });
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
  });

  it('gives a copy the focus and a ring, until the focus moves on', async () => {
    const user = userEvent.setup();
    const host = start();
    host.deliver('state', state());
    const copy = project({ id: 'p2', name: 'Garage bracket copy' });
    host.deliver('state', state({ projects: [copy, project()], highlightProject: 'p2' }));
    const card = screen.getByText('Garage bracket copy').closest('.project-card')!;
    expect(card.querySelector('.project-card-open')).toHaveFocus();
    expect(card).toHaveClass('added');

    // The next push names no project; the ring stays with the focus.
    host.deliver('state', state({ projects: [copy, project()], highlightProject: '' }));
    expect(card).toHaveClass('added');
    await user.tab();
    expect(card).not.toHaveClass('added');
  });
});
