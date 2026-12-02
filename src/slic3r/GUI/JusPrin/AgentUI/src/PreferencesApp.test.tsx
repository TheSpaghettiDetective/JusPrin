// The Preferences window's page against a scripted host: it draws what the
// app says is stored, sends one preferences_action per change, and draws the
// Agent's connection rows with the same components Agent setup uses.

import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { act, fireEvent, render, screen, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { PreferencesApp } from './PreferencesApp';
import { checkedAgo } from './components/Preferences';
import { Envelope, PreferencesPayload, PROTOCOL_NAME, PROTOCOL_VERSION, StatePayload } from './bridge/protocol';

class MockHost {
  received: Envelope[] = [];
  transport = { post: (json: string) => { this.received.push(JSON.parse(json)); } };

  deliver(type: string, payload: unknown): void {
    const envelope: Envelope = { protocol: PROTOCOL_NAME, version: PROTOCOL_VERSION, id: `h-${this.received.length}`, type, payload };
    act(() => { window.__jusprinBridge!.deliver(envelope); });
  }

  ofType(type: string): Envelope[] {
    return this.received.filter((envelope) => envelope.type === type);
  }

  lastOfType(type: string): Envelope | undefined {
    return [...this.received].reverse().find((envelope) => envelope.type === type);
  }
}

function preferences(overrides: Partial<PreferencesPayload> = {}): PreferencesPayload {
  return {
    kind: 'preferences',
    section: 'account',
    appearance: {
      language: 'en',
      languages: [{ code: 'en', name: 'English' }, { code: 'de_DE', name: 'Deutsch' }],
      theme: 'light',
      units: 'mm',
      restartFor: null,
    },
    view3d: {
      navigation: 'mouse', zoomToPointer: true, reverseZoom: false, freeCamera: false,
      leftDrag: 'rotate', middleDrag: 'pan', rightDrag: 'pan',
    },
    projects: {
      versionsFolder: 'C:/data/jusprin/projects', downloadPath: 'C:/Users/alex/Downloads',
      associations: true, open3mf: true, openModels: false, openLinks: false,
    },
    updates: { version: '2.0.0', status: 'notChecked', checked: null, available: null, checkUpdates: true, reportErrors: false },
    agent: {
      newChatProvider: 'openai',
      newChatChoices: [
        { provider: 'openai', model: 'gpt-5.4-mini', label: 'OpenAI' },
        { provider: 'anthropic', model: 'claude-opus-5-5', label: 'Anthropic' },
      ],
    },
    ...overrides,
  };
}

function state(session: PreferencesPayload): StatePayload {
  return {
    agent: { status: 'unavailable' },
    appearance: 'light',
    conversations: [],
    activeConversationId: '',
    conversation: [],
    streamingMessageId: null,
    context: null,
    session,
  } as unknown as StatePayload;
}

function connect(host: MockHost, session = preferences()) {
  expect(host.lastOfType('hello')).toBeTruthy();
  host.deliver('hello_ack', { version: PROTOCOL_VERSION, agent: { status: 'unavailable' }, appearance: 'light' });
  host.deliver('state', state(session));
}

const actionsSent = (host: MockHost) => host.ofType('preferences_action').map((envelope) => envelope.payload);

describe('Preferences', () => {
  let host: MockHost;
  beforeEach(() => { host = new MockHost(); window.sessionStorage.clear(); });

  it('opens on the section it was asked for, with the six sections and the link to OrcaSlicer’s window', () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'appearance' }));
    const nav = screen.getByRole('navigation', { name: 'Preference sections' });
    expect(within(nav).getAllByRole('button').map((button) => button.textContent)).toEqual([
      'Account', 'BYOAIBring Your Own AI', 'Appearance', '3D view', 'Projects & files', 'Updates', 'More preferences…',
    ]);
    expect(within(nav).getByText('The full preferences window from OrcaSlicer, which JusPrin is built on.')).toBeInTheDocument();
    expect(within(nav).getByRole('button', { name: 'Appearance' })).toHaveAttribute('aria-current', 'page');
    expect(screen.getByRole('heading', { name: 'Appearance', level: 2 })).toBeInTheDocument();
  });

  it('stays on its section when the page reloads, as a theme switch makes it', async () => {
    const first = render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    await userEvent.click(screen.getByRole('button', { name: '3D view' }));
    first.unmount();
    host = new MockHost();
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    expect(screen.getByRole('heading', { name: '3D view', level: 2 })).toBeInTheDocument();
  });

  it('opens OrcaSlicer’s own dialog from the link', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    await userEvent.click(screen.getByRole('button', { name: 'More preferences…' }));
    expect(actionsSent(host)).toEqual([{ action: 'orca_preferences' }]);
  });

  it('signs in to a JusPrin account with the same choices as first launch: Google, an emailed code or a password', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    const offer = screen.getByTestId('first-month-offer');
    expect(offer).toHaveTextContent('Sign up and get 500 free credits');
    expect(offer).toHaveTextContent('Good for your first month: about 500 Standard or 100 Expert messages.');
    expect(offer).toHaveTextContent('After that, 50 free credits a month. No card needed.');
    expect(offer.textContent).not.toMatch(/trial|\$/i);
    expect(within(offer).getByRole('button', { name: 'Continue with Google' })).toBeInTheDocument();

    // Sign up free: the address, then a code asked for at once.
    await userEvent.type(within(offer).getByRole('textbox', { name: 'Email' }), 'alex@example.com');
    await userEvent.click(within(offer).getByRole('button', { name: 'Sign up free' }));
    expect(host.lastOfType('account_email')?.payload).toEqual({ email: 'alex@example.com' });
    expect(host.lastOfType('account_send_code')).toBeTruthy();
    const step = { step: 'code', email: 'alex@example.com', busy: false, refusal: '', codeResent: false };
    host.deliver('account_status', { phase: 'email', email: step });
    expect(screen.getByText('Check your email.')).toBeInTheDocument();
    await userEvent.type(screen.getByRole('textbox', { name: 'Sign-in code' }), '418207');
    expect(host.lastOfType('account_code')?.payload).toEqual({ code: '418207' });
    host.deliver('account_status', { phase: 'email', email: { ...step, refusal: 'wrong_code' } });
    expect(screen.getByRole('alert')).toHaveTextContent('That code is wrong.');

    // Back from the code, the account is checked, then shown by its email.
    host.deliver('account_status', { phase: 'checking' });
    expect(screen.getByText('Signing you in…')).toBeInTheDocument();
    host.deliver('account_status', { phase: 'idle' });
    host.deliver('setup_keys', { keys: [{ provider: 'jusprin', hint: '…wxyz', rejected: false, account: 'alex@example.com' }] });
    expect(screen.getByTestId('agent-account-status')).toHaveTextContent('Signed in as alex@example.com');
    await userEvent.click(screen.getByRole('button', { name: 'Sign out' }));
    expect(host.lastOfType('setup_remove_key')?.payload).toEqual({ provider: 'jusprin' });

    // Signed out, the section points to the ways that need no account.
    host.deliver('setup_keys', { keys: [] });
    await userEvent.click(within(screen.getByRole('main')).getByRole('button', { name: 'BYOAI' }));
    expect(screen.getByRole('heading', { name: 'BYOAI', level: 2 })).toBeInTheDocument();
  });

  it('signs in with a password, and with Google in the browser, never on the server’s own page', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    await userEvent.type(screen.getByRole('textbox', { name: 'Email' }), 'alex@example.com');
    await userEvent.click(screen.getByRole('button', { name: 'Sign in' }));
    expect(host.lastOfType('account_email')?.payload).toEqual({ email: 'alex@example.com' });
    expect(host.lastOfType('account_send_code')).toBeUndefined();
    host.deliver('account_status', {
      phase: 'email', email: { step: 'choose', email: 'alex@example.com', busy: false, refusal: '', codeResent: false },
    });
    await userEvent.click(screen.getByRole('button', { name: 'Use a password instead' }));
    await userEvent.type(screen.getByLabelText('Password'), 'correct horse');
    await userEvent.click(screen.getByRole('button', { name: 'Sign in' }));
    expect(host.lastOfType('account_password')?.payload).toEqual({ password: 'correct horse' });
    await userEvent.click(screen.getByRole('button', { name: 'Forgot password' }));
    expect(host.lastOfType('account_open_link')?.payload).toEqual({ link: 'reset_password' });
    await userEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('account_cancel')).toBeTruthy();

    host.deliver('account_status', { phase: 'idle' });
    await userEvent.click(screen.getByRole('button', { name: 'Continue with Google' }));
    expect(host.lastOfType('account_sign_in')?.payload).toEqual({});
    host.deliver('account_status', { phase: 'browser', url: 'https://jusprinv2.obico.io/accounts/google/login/?process=login' });
    expect(screen.getByText('Finish in your browser.')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Open the browser again' }));
    expect(host.lastOfType('account_reopen')).toBeTruthy();
  });

  it('asks to sign in again when the account’s sign-in has ended, and says why one failed', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    host.deliver('setup_keys', { keys: [{ provider: 'jusprin', hint: '…wxyz', rejected: true, account: 'alex@example.com' }] });
    expect(screen.getByTestId('agent-account-status')).toHaveTextContent('Your sign-in for alex@example.com has ended');
    expect(screen.queryByRole('button', { name: 'Sign out' })).toBeNull();
    await userEvent.click(screen.getByRole('button', { name: 'Continue with Google' }));
    expect(host.lastOfType('account_sign_in')).toBeTruthy();

    host.deliver('account_status', {
      phase: 'idle', error: { code: 'sign_in_failed', message: 'Signing in didn’t finish. Nothing was saved. Try again.', retryable: true },
    });
    expect(screen.getByRole('alert')).toHaveTextContent('Signing in didn’t finish');
  });

  it('offers the new version, and turns to Updates, when the server refuses this release', async () => {
    const refusal = 'This version of JusPrin can no longer connect to JusPrin accounts. Get the new version to keep using your account.';
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    // Signing in, refused: the sign-in shows the server's words and the button.
    host.deliver('account_status', { phase: 'idle', error: { code: 'update_required', message: refusal, retryable: false } });
    expect(screen.getByRole('alert')).toHaveTextContent(refusal);
    await userEvent.click(screen.getByRole('button', { name: 'Get the new version…' }));
    expect(host.lastOfType('shell_action')?.payload).toEqual({ action: 'check_for_updates' });
    expect(screen.getByRole('button', { name: 'Updates' })).toHaveAttribute('aria-current', 'page');

    // Signed in, with the account's model list refused: the button takes Try again's place.
    await userEvent.click(screen.getByRole('button', { name: 'Account' }));
    host.deliver('account_status', { phase: 'idle' });
    host.deliver('setup_keys', { keys: [{ provider: 'jusprin', hint: '…wxyz', rejected: false, account: 'alex@example.com' }] });
    host.deliver('model_catalog', { defaultProvider: 'jusprin', providers: [{ id: 'jusprin', label: 'JusPrin',
      defaultModel: 'slicer-1', state: 'failed', models: [], updateMessage: refusal }] });
    expect(screen.getByTestId('agent-account-status')).toHaveTextContent('Signed in as alex@example.com · AI unavailable');
    expect(screen.getByText(refusal)).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Try again' })).toBeNull();
    const asked = host.ofType('shell_action').length;
    await userEvent.click(screen.getByRole('button', { name: 'Get the new version…' }));
    expect(host.ofType('shell_action')).toHaveLength(asked + 1);
    expect(screen.getByRole('button', { name: 'Updates' })).toHaveAttribute('aria-current', 'page');
  });

  it('says AI is unavailable when the account’s model list failed, and asks again on Try again', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host);
    host.deliver('setup_keys', { keys: [{ provider: 'jusprin', hint: '…wxyz', rejected: false, account: 'alex@example.com' }] });
    const catalog = (state: string) => ({
      defaultProvider: 'jusprin',
      providers: [{ id: 'jusprin', label: 'JusPrin', defaultModel: 'standard', state, models: [] }],
    });
    host.deliver('model_catalog', catalog('loading'));
    expect(screen.getByTestId('agent-account-status')).toHaveTextContent('Signed in as alex@example.com');
    expect(screen.queryByRole('button', { name: 'Try again' })).toBeNull();

    host.deliver('model_catalog', catalog('failed'));
    expect(screen.getByTestId('agent-account-status')).toHaveTextContent('Signed in as alex@example.com · AI unavailable');
    expect(screen.getByText('Your account and AI setup stay intact. Your own key or AI tool still works meanwhile.'))
      .toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Sign out' })).toBeNull();
    const asked = host.ofType('refresh_account').length;
    await userEvent.click(screen.getByRole('button', { name: 'Try again' }));
    expect(host.ofType('refresh_account')).toHaveLength(asked + 1);
    // Waiting on the answer, it can't be pressed again.
    expect(screen.getByRole('button', { name: 'Try again' })).toBeDisabled();

    host.deliver('model_catalog', catalog('failed'));
    expect(screen.getByRole('button', { name: 'Try again' })).toBeEnabled();
    host.deliver('model_catalog', catalog('ready'));
    expect(screen.getByTestId('agent-account-status')).toHaveTextContent(/^Signed in as alex@example\.com$/);
    expect(screen.getByRole('button', { name: 'Sign out' })).toBeInTheDocument();
  });

  it('keeps the JusPrin account out of BYOAI, among the API keys or on its own', () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
    host.deliver('setup_keys', { keys: [{ provider: 'jusprin', hint: '…wxyz', rejected: false, account: 'alex@example.com' }] });
    expect(screen.queryByTestId('agent-key-jusprin')).toBeNull();
    expect(screen.queryByTestId('agent-account')).toBeNull();
    // Signed in, there is nothing to point to in Account.
    expect(screen.queryByText(/Rather use JusPrin’s own AI/)).toBeNull();
  });

  it('points someone with no JusPrin account from BYOAI to Account, and says what JusPrin’s AI specializes in', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
    host.deliver('setup_keys', { keys: [{ provider: 'openai', hint: '…a1b2', rejected: false }] });
    const note = screen.getByText(/Rather use JusPrin’s own AI/);
    expect(note).toHaveTextContent('Rather use JusPrin’s own AI, which specializes in 3D printing? Sign up in Account.');
  });

  describe('Account’s credits and usage', () => {
    const chat = (letter: string) => letter.repeat(32);
    const usageAccount = {
      credits: {
        total: 562,
        lots: [
          { kind: 'pack', credits: 500, granted: 500, expires_at: null },
          { kind: 'signup', credits: 62, granted: 500, expires_at: '2026-12-01T12:00:00+00:00' },
        ],
      },
      plan: null,
      v1_subscription: null,
      usage_30d: {
        credits: 438,
        days: [
          { date: '2026-11-12', credits: 230 }, { date: '2026-11-14', credits: 150 },
          { date: '2026-11-18', credits: 18 }, { date: '2026-11-19', credits: 40 },
        ],
        activity: [
          { date: '2026-11-19', chat_id: chat('a'), tier: 'expert', messages: 8, credits: 40 },
          { date: '2026-11-18', chat_id: chat('b'), tier: 'basic', messages: 18, credits: 18 },
          { date: '2026-11-15', kind: 'report', title: 'Print report · Vent Grille', credits: 25 },
          { date: '2026-11-14', chat_id: chat('c'), tier: 'expert', messages: 30, credits: 150 },
          { date: '2026-11-12', chat_id: chat('d'), tier: 'expert', messages: 46, credits: 230 },
          { date: '2026-11-12', chat_id: chat('e'), tier: 'expert', messages: 1, credits: 5 },
        ],
      },
    };
    const chatTitles = {
      [chat('a')]: 'Resizing a Print to Fit the Bambu A1 mini',
      [chat('b')]: 'Stringing on a PETG Bracket',
      [chat('c')]: 'First Layer Lifting on a Long Plate',
      [chat('d')]: 'Warping on a Wide ABS Panel',
    };
    const signedIn = { keys: [{ provider: 'jusprin', hint: '…wxyz', rejected: false, account: 'alex@example.com' }] };
    const zone = process.env.TZ;

    beforeEach(() => {
      vi.useFakeTimers({ toFake: ['Date'] });
      vi.setSystemTime(new Date('2026-11-19T20:00:00Z'));
      // West of Greenwich, where a gateway day read as local time would show the day before.
      process.env.TZ = 'America/Los_Angeles';
    });
    afterEach(() => {
      vi.useRealTimers();
      process.env.TZ = zone;
    });

    it('shows nothing of the account until it is signed in and has answered', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('account', { account: usageAccount, chatTitles });
      expect(screen.queryByRole('button', { name: 'Billing and usage' })).toBeNull();
      host.deliver('account', { account: null, chatTitles: {} });
      host.deliver('setup_keys', signedIn);
      expect(screen.queryByRole('button', { name: 'Billing and usage' })).toBeNull();
    });

    it('says what signing out keeps once signed in, and what needs no account before', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      expect(screen.getByText(/Local work never needs an account/)).toBeInTheDocument();
      expect(screen.queryByText(/Signing out keeps/)).toBeNull();

      host.deliver('setup_keys', signedIn);
      expect(screen.queryByText(/Local work never needs an account/)).toBeNull();
      expect(screen.getByText('Signing out keeps your projects, printers and API keys on this computer.')).toBeInTheDocument();
    });

    it('asks for the account again when the window gets the focus back, as after buying in the browser', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      expect(host.ofType('refresh_account')).toHaveLength(0);
      window.dispatchEvent(new Event('focus'));
      expect(host.ofType('refresh_account')).toHaveLength(1);
    });

    it('draws the plan, a bar per kind of credit, and the doors to the server’s pages', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('setup_keys', signedIn);
      host.deliver('account', { account: usageAccount, chatTitles });

      expect(screen.getByText('No plan')).toBeInTheDocument();
      expect(screen.getByText('Each message you send costs credits: Standard 1, Expert 5.')).toBeInTheDocument();
      // Two bars, so the order they go down in is said.
      expect(screen.getByText('Expiring credits are used first.')).toBeInTheDocument();
      expect(screen.getByText('562 credits left')).toBeInTheDocument();
      expect(screen.getByText('62 of 500 left')).toBeInTheDocument();
      expect(screen.getByText('Expires 1 Dec')).toBeInTheDocument();
      expect(screen.getByText('Never expire')).toBeInTheDocument();

      // Usage is on the server's Billing and usage page; both pages open in the app's sheet.
      expect(screen.queryByText(/used in the last/)).toBeNull();
      fireEvent.click(screen.getByRole('button', { name: 'Get more credits' }));
      expect(host.lastOfType('shell_action')?.payload).toEqual({ action: 'open_server_page', page: 'prices', from: 'account' });
      fireEvent.click(screen.getByRole('button', { name: 'Billing and usage' }));
      expect(host.lastOfType('shell_action')?.payload).toEqual({ action: 'open_server_page', page: 'billing', from: 'account' });
    });

    it('names a plan and when it renews', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('setup_keys', signedIn);
      host.deliver('account', {
        account: {
          ...usageAccount,
          credits: { total: 640, lots: [{ kind: 'subscription', credits: 640, granted: 1000, expires_at: '2026-12-01T12:00:00+00:00' }] },
          plan: { id: 'jusprin-workshop-monthly', name: 'Workshop', renews_at: '2026-12-01T12:00:00+00:00', unlimited_basic: true },
          usage_30d: { credits: 0, days: [], activity: [] },
        },
        chatTitles: {},
      });
      expect(screen.getByText('Workshop')).toBeInTheDocument();
      expect(screen.getByText('Renews 1 Dec.')).toBeInTheDocument();
      expect(screen.getByText('Workshop credits')).toBeInTheDocument();
      // One kind of credit: nothing to say about which goes first.
      expect(screen.queryByText('Expiring credits are used first.')).toBeNull();
      expect(screen.queryByText(/Each message you send costs/)).toBeNull();
    });

    it('says when a cancelled plan ends instead of when it renews', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('setup_keys', signedIn);
      host.deliver('account', {
        account: {
          ...usageAccount,
          plan: { id: 'jusprin-hobby-monthly', name: 'Hobby', renews_at: null, ends_at: '2026-12-10T17:50:10+00:00',
            unlimited_basic: false, price_line: '$10 a month.' },
        },
        chatTitles: {},
      });
      expect(screen.getByText('$10 a month. Ends 10 Dec.')).toBeInTheDocument();
      expect(screen.queryByText(/Renews/)).toBeNull();
    });

    it('shows the price line the server wrote before the renewal date', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('setup_keys', signedIn);
      host.deliver('account', {
        account: {
          ...usageAccount,
          plan: { id: 'jusprin-workshop-monthly', name: 'Workshop', renews_at: '2026-12-01T12:00:00+00:00', unlimited_basic: true,
            price_line: '$16 a month with Obico Premium’s 20% off.' },
        },
        chatTitles: {},
      });
      expect(screen.getByText('$16 a month with Obico Premium’s 20% off. Renews 1 Dec.')).toBeInTheDocument();
    });

    it('names the year of a renewal that isn’t this year', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('setup_keys', signedIn);
      host.deliver('account', {
        account: {
          ...usageAccount,
          plan: { id: 'jusprin-hobby-yearly', name: 'Hobby', renews_at: '2027-11-04T12:00:00+00:00', unlimited_basic: false,
            price_line: '$100 a year.' },
        },
        chatTitles: {},
      });
      expect(screen.getByText('$100 a year. Renews 4 Nov 2027.')).toBeInTheDocument();
    });

    it('deletes the account after the server’s warning, and says so when it fails', () => {
      const warning = 'Your Workshop plan ends today, and the 1,640 credits left on alex@example.com are removed with everything JusPrin keeps for this account. This can’t be undone.';
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('setup_keys', signedIn);
      host.deliver('account', { account: { ...usageAccount, delete_warning: warning }, chatTitles: {} });

      fireEvent.click(screen.getByRole('button', { name: 'Delete account…' }));
      const dialog = screen.getByRole('dialog', { name: 'Delete your JusPrin account?' });
      expect(within(dialog).getByText(warning)).toBeInTheDocument();
      // Cancel sends nothing.
      fireEvent.click(within(dialog).getByRole('button', { name: 'Cancel' }));
      expect(screen.queryByRole('dialog')).toBeNull();
      expect(host.ofType('delete_account')).toHaveLength(0);

      fireEvent.click(screen.getByRole('button', { name: 'Delete account…' }));
      fireEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Delete account' }));
      expect(host.ofType('delete_account')).toHaveLength(1);
      expect(within(screen.getByRole('dialog')).getByRole('button', { name: 'Deleting…' })).toBeDisabled();
      expect(within(screen.getByRole('dialog')).getByRole('button', { name: 'Cancel' })).toBeDisabled();

      host.deliver('account_deleted', { deleted: false });
      expect(within(screen.getByRole('dialog')).getByRole('alert')).toHaveTextContent('The account couldn’t be deleted.');
      fireEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Delete account' }));
      expect(host.ofType('delete_account')).toHaveLength(2);
      expect(within(screen.getByRole('dialog')).queryByRole('alert')).toBeNull();

      // No answer is the network's; an ended sign-in is said in the app's
      // sentence; ours is said by the app's report window, not here.
      const press = () => fireEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Delete account' }));
      host.deliver('account_deleted', { deleted: false, error: { code: 'network_error', message: '', retryable: true } });
      expect(within(screen.getByRole('dialog')).getByRole('alert')).toHaveTextContent('Check your internet connection');
      press();
      const ended = 'Your JusPrin sign-in has ended. Sign in again in Preferences, then try again.';
      host.deliver('account_deleted', { deleted: false, error: { code: 'invalid_credentials', message: ended, retryable: false } });
      expect(within(screen.getByRole('dialog')).getByRole('alert')).toHaveTextContent(ended);
      press();
      host.deliver('account_deleted', { deleted: false, error: { code: 'unexpected', message: '', retryable: false } });
      expect(within(screen.getByRole('dialog')).queryByRole('alert')).toBeNull();
      expect(within(screen.getByRole('dialog')).getByRole('button', { name: 'Delete account' })).toBeEnabled();
      press();

      // Deleted: the host signs out, and Account shows the signed-out form.
      host.deliver('account_deleted', { deleted: true });
      host.deliver('setup_keys', { keys: [] });
      host.deliver('account', { account: null, chatTitles: {} });
      expect(screen.queryByRole('dialog')).toBeNull();
      expect(screen.queryByRole('button', { name: 'Delete account…' })).toBeNull();
    });

    it('warns in its own words when the server sent none', () => {
      render(<PreferencesApp getTransport={() => host.transport} />);
      connect(host);
      host.deliver('setup_keys', signedIn);
      host.deliver('account', { account: usageAccount, chatTitles: {} });
      fireEvent.click(screen.getByRole('button', { name: 'Delete account…' }));
      expect(within(screen.getByRole('dialog')).getByText(
        'Any plan ends, and the credits on alex@example.com are removed with everything JusPrin keeps for this account. This can’t be undone.',
      )).toBeInTheDocument();
    });
  });

  it('draws the Agent section with setup’s rows and their messages', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
    expect(host.lastOfType('mcp_catalog')).toBeTruthy();
    host.deliver('setup_keys', { keys: [{ provider: 'anthropic', hint: 'sk-ant-…a1b2', rejected: false }] });
    host.deliver('mcp_catalog', { tools: [{ id: 'claude-code', name: 'Claude Code', detected: true, cli: true, text: 'claude mcp add jusprin' }], helperPresent: true });

    expect(screen.queryByTestId('agent-account')).toBeNull();
    expect(screen.getByRole('heading', { name: 'Your own API key' })).toBeInTheDocument();
    expect(screen.getByTestId('agent-key-anthropic-standing')).toHaveTextContent('Key saved on this computer');
    expect(screen.getByRole('heading', { name: 'Connect an AI tool you already use' })).toBeInTheDocument();

    await userEvent.click(screen.getByRole('button', { name: 'Add OpenAI key' }));
    await userEvent.type(screen.getByLabelText('OpenAI API key'), 'sk-test');
    await userEvent.click(screen.getByRole('button', { name: 'Check key' }));
    expect(host.lastOfType('setup_check_key')?.payload).toEqual({ provider: 'openai', apiKey: 'sk-test' });

    await userEvent.click(screen.getByRole('button', { name: 'Remove Anthropic key' }));
    expect(host.lastOfType('setup_remove_key')?.payload).toEqual({ provider: 'anthropic' });

    // A tool's Connect… opens that tool's own screen, and its way back is the section.
    await userEvent.click(screen.getByRole('button', { name: 'Connect Claude Code' }));
    expect(screen.getByTestId('setup-local-prepare')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Close' }));
    expect(screen.getByRole('heading', { name: 'BYOAI', level: 2 })).toBeInTheDocument();
  });

  it('sets up a model on this computer: finds the models at an address, checks the one picked, then shows it', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
    host.deliver('setup_keys', { keys: [] });
    const group = () => within(screen.getByRole('region', { name: 'A model on this computer' }));
    expect(group().getByText('Not set up')).toBeInTheDocument();

    await userEvent.click(group().getByRole('button', { name: 'Set up' }));
    expect(group().getByLabelText('Address of the app that runs the model')).toHaveValue('http://127.0.0.1:11434');
    await userEvent.click(group().getByRole('button', { name: 'Find models' }));
    expect(host.lastOfType('local_find')?.payload).toEqual({ address: 'http://127.0.0.1:11434' });

    host.deliver('local_status', { phase: 'finding', address: 'http://127.0.0.1:11434' });
    expect(group().getByText('Looking for models at 127.0.0.1:11434…')).toBeInTheDocument();
    host.deliver('local_status', {
      phase: 'models', address: 'http://127.0.0.1:11434', runtime: 'Ollama',
      models: [{ id: 'qwen3.5:9b', tools: true, images: true }, { id: 'llama3.2:latest', tools: true, images: false }],
    });
    expect(group().getByText('Ollama at 127.0.0.1:11434 has 2 models. Pick the one your chats should use.')).toBeInTheDocument();
    expect(group().getByRole('radio', { name: /qwen3\.5:9b/ })).toBeChecked();
    expect(group().getByText('Can’t see pictures. The AI works without seeing your model.')).toBeInTheDocument();

    await userEvent.click(group().getByRole('radio', { name: /llama3\.2:latest/ }));
    await userEvent.click(group().getByRole('button', { name: 'Use this model' }));
    expect(host.lastOfType('local_check')?.payload).toEqual({ model: 'llama3.2:latest' });
    host.deliver('local_status', { phase: 'checking', model: 'llama3.2:latest' });
    expect(group().getByText('Checking llama3.2:latest. A local model can take a minute to answer the first time.')).toBeInTheDocument();

    host.deliver('local_status', { phase: 'verified', model: 'llama3.2:latest' });
    host.deliver('setup_keys', { keys: [], local: { address: '127.0.0.1:11434', model: 'llama3.2:latest', runtime: 'Ollama', images: false } });
    expect(group().getByTestId('agent-local-standing')).toHaveTextContent(/Chats can use\s*llama3\.2:latest/);
    expect(group().getByText('Ollama at 127.0.0.1:11434')).toBeInTheDocument();
    expect(group().getByText('This model can’t see pictures, so the AI works without seeing your model.')).toBeInTheDocument();

    await userEvent.click(group().getByRole('button', { name: 'Remove' }));
    expect(host.lastOfType('local_remove')).toBeTruthy();
  });

  it('sends the output limit the person set with the check, and Change shows the one saved', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
    host.deliver('setup_keys', { keys: [], local: { address: '192.168.1.132:6666', model: 'kimi-k3.1-pro', runtime: '', images: true } });
    const group = () => within(screen.getByRole('region', { name: 'A model on this computer' }));

    await userEvent.click(group().getByRole('button', { name: 'Change' }));
    host.deliver('local_status', { phase: 'models', address: 'http://192.168.1.132:6666', runtime: '',
      models: [{ id: 'kimi-k3.1-pro' }] });
    const limit = group().getByLabelText('Output limit (optional)');
    expect(limit).toHaveValue('');
    expect(limit).toHaveAccessibleDescription('The most tokens one reply may use. Leave blank to use the limit of the app that runs the model.');
    // Only digits go in.
    await userEvent.type(limit, '16,000x');
    expect(limit).toHaveValue('16000');
    await userEvent.click(group().getByRole('button', { name: 'Use this model' }));
    expect(host.lastOfType('local_check')?.payload).toEqual({ model: 'kimi-k3.1-pro', maxOutputTokens: 16000 });
    host.deliver('local_status', { phase: 'verified', model: 'kimi-k3.1-pro' });
    host.deliver('setup_keys', { keys: [], local: { address: '192.168.1.132:6666', model: 'kimi-k3.1-pro', runtime: '', images: true, maxOutputTokens: 16000 } });

    // Change starts from the saved limit; clearing it sends none.
    await userEvent.click(group().getByRole('button', { name: 'Change' }));
    host.deliver('local_status', { phase: 'models', address: 'http://192.168.1.132:6666', runtime: '',
      models: [{ id: 'kimi-k3.1-pro' }] });
    expect(group().getByLabelText('Output limit (optional)')).toHaveValue('16000');
    await userEvent.clear(group().getByLabelText('Output limit (optional)'));
    await userEvent.click(group().getByRole('button', { name: 'Use this model' }));
    expect(host.lastOfType('local_check')?.payload).toEqual({ model: 'kimi-k3.1-pro' });
  });

  it('shows what the app says went wrong where the person can fix it, and Change looks at the same address again', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
    host.deliver('setup_keys', { keys: [], local: { address: '127.0.0.1:1234', model: 'qwen/qwen3-4b', runtime: 'LM Studio', images: true } });
    const group = () => within(screen.getByRole('region', { name: 'A model on this computer' }));

    await userEvent.click(group().getByRole('button', { name: 'Change' }));
    expect(host.lastOfType('local_find')?.payload).toEqual({ address: 'http://127.0.0.1:1234' });
    host.deliver('local_status', {
      phase: 'error',
      error: { code: 'local_unreachable', message: 'Nothing is answering at 127.0.0.1:1234. Start Ollama or LM Studio, then try again.', retryable: true },
    });
    expect(group().getByRole('alert')).toHaveTextContent('Nothing is answering at 127.0.0.1:1234.');
    expect(group().getByLabelText('Address of the app that runs the model')).toHaveAttribute('aria-invalid', 'true');

    await userEvent.click(group().getByRole('button', { name: 'Find models' }));
    host.deliver('local_status', { phase: 'models', address: 'http://127.0.0.1:1234', runtime: 'LM Studio',
      models: [{ id: 'qwen/qwen3-4b', tools: true, images: false }, { id: 'google/gemma-3-4b', tools: false, images: true }] });
    // The stored model is the one picked to begin with.
    expect(group().getByRole('radio', { name: /qwen\/qwen3-4b/ })).toBeChecked();
    expect(group().getByText(/its context length in LM Studio must be at least 32k/)).toBeInTheDocument();
    await userEvent.click(group().getByRole('radio', { name: /google\/gemma-3-4b/ }));
    await userEvent.click(group().getByRole('button', { name: 'Use this model' }));
    host.deliver('local_status', {
      phase: 'error',
      error: { code: 'local_cant_run', message: 'This model can’t run the app’s tools. Pick a model with tool support and a context of at least 32k.', retryable: false },
    });
    expect(group().getByRole('alert')).toHaveTextContent('This model can’t run the app’s tools.');
    // The saved model is still what chats use until another one passes.
    expect(group().getByTestId('agent-local-standing')).toHaveTextContent(/Chats can use\s*qwen\/qwen3-4b/);
    expect(group().queryByText('Not set up')).not.toBeInTheDocument();

    await userEvent.click(group().getByRole('button', { name: 'How to check and change this' }));
    expect(host.lastOfType('shell_action')?.payload).toEqual({ action: 'open_link',
      url: 'https://github.com/TheSpaghettiDetective/JusPrin/blob/main/docs/guide/ai-chats-and-account.md#use-a-model-on-this-computer' });
    await userEvent.click(group().getByRole('button', { name: 'Cancel' }));
    expect(group().getByTestId('agent-local-standing')).toHaveTextContent(/Chats can use\s*qwen\/qwen3-4b/);
  });

  it('sends one change per control, by the name the app writes it under', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'appearance' }));
    await userEvent.click(screen.getByRole('radio', { name: 'Dark' }));
    await userEvent.click(screen.getByRole('radio', { name: 'Inches' }));
    await userEvent.click(screen.getByRole('button', { name: 'Language: English' }));
    await userEvent.click(screen.getByRole('menuitemradio', { name: 'Deutsch' }));

    await userEvent.click(screen.getByRole('button', { name: '3D view' }));
    await userEvent.click(screen.getByRole('checkbox', { name: /Zoom toward the pointer/ }));
    await userEvent.click(screen.getByRole('button', { name: 'Left-drag: Turn the view' }));
    await userEvent.click(screen.getByRole('menuitemradio', { name: 'Pan' }));

    await userEvent.click(screen.getByRole('button', { name: 'Updates' }));
    await userEvent.click(screen.getByRole('checkbox', { name: /New JusPrin versions/ }));
    await userEvent.click(screen.getByRole('checkbox', { name: /Report errors to the JusPrin team automatically/ }));

    expect(actionsSent(host)).toEqual([
      { action: 'set', name: 'theme', value: 'dark' },
      { action: 'set', name: 'units', value: 'in' },
      { action: 'set', name: 'language', value: 'de_DE' },
      { action: 'set', name: 'zoomToPointer', value: false },
      { action: 'set', name: 'leftDrag', value: 'pan' },
      { action: 'set', name: 'checkUpdates', value: false },
      { action: 'set', name: 'reportErrors', value: true },
    ]);
  });

  it('draws what the app sent back, not what was clicked', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'appearance' }));
    await userEvent.click(screen.getByRole('radio', { name: 'Dark' }));
    expect(screen.getByRole('radio', { name: 'Light' })).toHaveAttribute('aria-checked', 'true');
    host.deliver('preferences', preferences({ section: 'appearance', appearance: { ...preferences().appearance, theme: 'dark' } }));
    expect(screen.getByRole('radio', { name: 'Dark' })).toHaveAttribute('aria-checked', 'true');
  });

  it('offers file associations only where the app has them', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'projects' }));
    expect(screen.getByRole('heading', { name: 'Open with JusPrin' })).toBeInTheDocument();
    await userEvent.click(screen.getByRole('checkbox', { name: /STL and STEP models/ }));
    await userEvent.click(screen.getByRole('button', { name: 'Show folder' }));
    await userEvent.click(screen.getByRole('button', { name: 'Change…' }));
    expect(actionsSent(host)).toEqual([
      { action: 'set', name: 'openModels', value: true },
      { action: 'show_versions' },
      { action: 'choose_downloads' },
    ]);
    host.deliver('preferences', preferences({ section: 'projects', projects: { ...preferences().projects, associations: false } }));
    expect(screen.queryByRole('heading', { name: 'Open with JusPrin' })).not.toBeInTheDocument();
  });

  it('marks Updates when a newer version was found and offers it', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    const available = { version: '2.1.0', url: 'https://example.invalid', published: '2026-11-02T10:00:00Z', notes: '## Fixes\n\n- Slices faster' };
    connect(host, preferences({ section: 'updates', updates: { ...preferences().updates, status: 'available', checked: 1_800_000_000, available } }));
    expect(screen.getByRole('img', { name: 'Update available' })).toBeInTheDocument();
    expect(screen.getByText('JusPrin 2.1.0 is available')).toBeInTheDocument();
    expect(screen.getByText(/you have 2\.0\.0/)).toBeInTheDocument();
    expect(screen.getByRole('heading', { name: 'Release notes' })).toBeInTheDocument();
    expect(screen.getByText('Slices faster')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Download' }));
    await userEvent.click(screen.getByRole('button', { name: 'Skip this version' }));
    expect(actionsSent(host)).toEqual([{ action: 'open_update' }, { action: 'skip_update', version: '2.1.0' }]);
  });

  it('checks for a new version on Check now and shows the check under way', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'updates' }));
    expect(screen.getByText('JusPrin 2.0.0')).toBeInTheDocument();
    expect(screen.getByText('Not checked yet')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Check now' }));
    expect(actionsSent(host)).toEqual([{ action: 'check_updates' }]);

    host.deliver('preferences', preferences({ section: 'updates', updates: { ...preferences().updates, status: 'checking' } }));
    expect(screen.getByRole('button', { name: 'Checking…' })).toBeDisabled();
    expect(screen.getByRole('progressbar', { name: 'Checking for a newer version' })).toBeInTheDocument();

    const now = Date.now() / 1000;
    host.deliver('preferences', preferences({ section: 'updates', updates: { ...preferences().updates, status: 'upToDate', checked: now - 2 * 3600 } }));
    expect(screen.getByText('Up to date · checked 2 hours ago')).toBeInTheDocument();
    expect(screen.queryByRole('img', { name: 'Update available' })).not.toBeInTheDocument();
  });

  it('says quietly when the check could not reach GitHub, and offers another try', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    const checked = Date.now() / 1000 - 3 * 86400;
    connect(host, preferences({ section: 'updates', updates: { ...preferences().updates, status: 'failed', checked } }));
    expect(screen.getByText('Couldn’t reach GitHub · last checked 3 days ago')).toBeInTheDocument();
    expect(screen.getByText('JusPrin tries again tomorrow, or the next time it starts.')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Try again' }));
    expect(actionsSent(host)).toEqual([{ action: 'check_updates' }]);
  });

  it('does not promise another try when automatic checks are off', () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'updates', updates: { ...preferences().updates, status: 'failed', checkUpdates: false } }));
    expect(screen.getByText('Automatic checks are off.')).toBeInTheDocument();
    expect(screen.queryByText(/tries again tomorrow/)).toBeNull();
    expect(screen.getByRole('button', { name: 'Try again' })).toBeEnabled();
  });

  it('turns the daily check off, and says what it sends', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'updates' }));
    expect(screen.queryByRole('checkbox', { name: /Stable releases only/ })).not.toBeInTheDocument();
    const daily = screen.getByRole('checkbox', { name: /New JusPrin versions/ });
    expect(daily).toHaveAccessibleName(/Nothing about you or your projects is sent/);
    await userEvent.click(daily);
    expect(actionsSent(host)).toEqual([{ action: 'set', name: 'checkUpdates', value: false }]);
  });

  it('says built-in profiles come with each release, with nothing to switch', () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'updates' }));
    expect(screen.getByText('Built-in printer and filament profiles')).toBeInTheDocument();
    expect(screen.getByText('Update with each JusPrin release. Your own presets never change.')).toBeInTheDocument();
    expect(screen.queryByRole('checkbox', { name: /profiles/ })).not.toBeInTheDocument();
  });

  it('leaves updates to the Microsoft Store for a Store install', () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'updates', updates: { ...preferences().updates, status: 'store' } }));
    expect(screen.getByText('Updates come from the Microsoft Store.')).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Check now' })).not.toBeInTheDocument();
    expect(screen.queryByRole('checkbox', { name: /New JusPrin versions/ })).not.toBeInTheDocument();
  });

  it('says how long ago the last check was', () => {
    const now = 1_800_000_000 * 1000;
    expect(checkedAgo(1_800_000_000 - 20, now)).toBe('just now');
    expect(checkedAgo(1_800_000_000 - 60, now)).toBe('1 minute ago');
    expect(checkedAgo(1_800_000_000 - 45 * 60, now)).toBe('45 minutes ago');
    expect(checkedAgo(1_800_000_000 - 3600, now)).toBe('1 hour ago');
    expect(checkedAgo(1_800_000_000 - 30 * 3600, now)).toBe('yesterday');
    expect(checkedAgo(1_800_000_000 - 5 * 86400, now)).toBe('5 days ago');
  });

  it('offers a restart for a new language, and puts the offer away on Later', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'appearance' }));
    expect(screen.queryByText(/after it restarts/)).not.toBeInTheDocument();
    const waiting = preferences({ section: 'appearance', appearance: { ...preferences().appearance, language: 'de_DE', restartFor: 'Deutsch' } });
    host.deliver('preferences', waiting);
    expect(screen.getByRole('status')).toHaveTextContent('JusPrin will use Deutsch after it restarts.');
    await userEvent.click(screen.getByRole('button', { name: 'Restart now' }));
    expect(actionsSent(host)).toEqual([{ action: 'restart' }]);
    await userEvent.click(screen.getByRole('button', { name: 'Later' }));
    expect(screen.queryByText(/after it restarts/)).not.toBeInTheDocument();
  });

  it('chooses what new chats start with among the providers that have a key', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
    await userEvent.click(screen.getByRole('button', { name: 'Model: gpt-5.4-mini · OpenAI' }));
    await userEvent.click(screen.getByRole('menuitemradio', { name: 'claude-opus-5-5 · Anthropic' }));
    expect(actionsSent(host)).toEqual([{ action: 'set', name: 'newChatProvider', value: 'anthropic' }]);
  });

  it('names the JusPrin account as JusPrin, not by its model alias', async () => {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent', agent: { newChatProvider: 'jusprin', newChatChoices: [
      { provider: 'jusprin', model: 'slicer-1', label: 'JusPrin' },
      { provider: 'openai', model: 'gpt-5.4-mini', label: 'OpenAI' },
    ] } }));
    await userEvent.click(screen.getByRole('button', { name: 'Model: JusPrin' }));
    expect(screen.getByRole('menuitemradio', { name: 'gpt-5.4-mini · OpenAI' })).toBeInTheDocument();
  });
});

// Agent setup's rows, which live in Preferences › Agent: the one place an
// agent is set up or changed, whichever surface sent the person there.
describe('Preferences › Agent', () => {
  let host: MockHost;
  beforeEach(() => { host = new MockHost(); window.sessionStorage.clear(); });

  function openAgentSection() {
    render(<PreferencesApp getTransport={() => host.transport} />);
    connect(host, preferences({ section: 'agent' }));
  }

  const openApiKeyScreen = openAgentSection;

  // Both branches of the flow start here: 'claude' runs a CLI command,
  // 'cursor' edits a settings file.
  function openToolCatalog() {
    openAgentSection();
    host.deliver('mcp_catalog', {
      helperPresent: true,
      liveUrl: 'http://127.0.0.1:9/mcp',
      tools: [
        {
          id: 'claude',
          name: 'Claude Code',
          detected: false,
          cli: true,
          text: "claude mcp add --scope user --transport stdio jusprin -- '/tmp/jusprin-mcp' --discovery '/tmp/mcp.json'",
          configPath: '/home/u/.claude.json',
        },
        {
          id: 'cursor',
          name: 'Cursor',
          detected: true,
          cli: false,
          text: '{"mcpServers":{"jusprin":{"command":"/tmp/jusprin-mcp","args":["--discovery","/tmp/mcp.json"]}}}',
          configPath: '/tmp/mcp.json',
        },
      ],
    });
  }

  function openCursorReview() {
    openToolCatalog();
    fireEvent.click(screen.getByRole('button', { name: 'Connect Cursor' }));
    host.deliver('mcp_preview', {
      toolId: 'cursor',
      path: '/tmp/mcp.json',
      previous: '{}',
      next: '{"command":"/tmp/jusprin-mcp","args":["--discovery","/tmp/mcp.json"]}',
      root: 'mcpServers',
    });
  }

  // Each provider has a row of its own (canvas "API key · one row per
  // provider · every state", 2026-10-21), so which ones have a key is visible
  // at a glance.
  const row = (provider: string) => within(screen.getByTestId(`agent-key-${provider}`));

  it('shows one row per provider this build can verify, each with its own Add key', () => {
    openApiKeyScreen();

    expect(screen.queryByRole('tablist')).not.toBeInTheDocument();
    for (const [id, name] of [['anthropic', 'Anthropic'], ['openai', 'OpenAI'], ['openrouter', 'OpenRouter']]) {
      expect(row(id).getByText(name)).toBeInTheDocument();
      expect(row(id).getByText('No key')).toBeInTheDocument();
      expect(row(id).getByRole('button', { name: `Add ${name} key` })).toBeEnabled();
    }
    expect(screen.queryByRole('textbox')).not.toBeInTheDocument();
    expect(screen.getByText('Billed by your provider, not JusPrin. Stored on this computer only.')).toBeInTheDocument();
    expect(screen.getByText('Every chat can pick a model from these providers in its message box.')).toBeInTheDocument();
  });

  it('sends an Anthropic key under its own id', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add Anthropic key' }));
    const field = screen.getByLabelText('Anthropic API key');
    expect(field).toHaveAttribute('placeholder', 'Paste your Anthropic key (sk-ant-…)');
    await userEvent.type(field, 'sk-ant-test');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    expect(host.lastOfType('setup_check_key')!.payload).toEqual({ provider: 'anthropic', apiKey: 'sk-ant-test' });
  });

  it('sends the key to the host, locks it while it is checked, and shows it saved once it passes', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add OpenAI key' }));

    // An empty field cannot be submitted.
    expect(screen.getByRole('button', { name: 'Check key' })).toBeDisabled();

    await userEvent.type(screen.getByLabelText('OpenAI API key'), 'sk-test-key');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));

    const sent = host.lastOfType('setup_check_key');
    expect(sent).toBeTruthy();
    expect(sent!.payload).toEqual({ provider: 'openai', apiKey: 'sk-test-key' });

    host.deliver('setup_status', { phase: 'checking', provider: 'openai' });
    expect(row('openai').getByText('Checking with OpenAI…')).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Check key' })).not.toBeInTheDocument();
    // The key in question stays visible, locked, and only by its known start.
    expect(screen.getByLabelText('OpenAI API key')).toBeDisabled();
    expect(screen.getByLabelText('OpenAI API key')).toHaveValue(`sk-${'•'.repeat(16)}`);
    // Nothing else starts while a check runs.
    expect(screen.getByRole('button', { name: 'Add Anthropic key' })).toBeDisabled();

    host.deliver('setup_status', { phase: 'verified', provider: 'openai', elapsedMs: 812 });
    host.deliver('setup_keys', { keys: [{ provider: 'openai', hint: 'sk-proj-…7Qm2', rejected: false }] });
    expect(screen.queryByLabelText('OpenAI API key')).not.toBeInTheDocument();
    expect(screen.getByTestId('agent-key-openai-standing')).toHaveTextContent('Key saved on this computersk-proj-…7Qm2');
  });

  it('sends an OpenRouter key under its own id', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add OpenRouter key' }));

    const field = screen.getByLabelText('OpenRouter API key');
    expect(field).toHaveAttribute('placeholder', 'Paste your OpenRouter key (sk-or-…)');
    await userEvent.type(field, 'sk-or-test');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    expect(host.lastOfType('setup_check_key')!.payload).toEqual({ provider: 'openrouter', apiKey: 'sk-or-test' });

    host.deliver('setup_status', { phase: 'verified', provider: 'openrouter', elapsedMs: 640 });
    host.deliver('setup_keys', { keys: [{ provider: 'openrouter', hint: 'sk-or-…t3st', rejected: false }] });
    expect(screen.getByTestId('agent-key-openrouter-standing')).toHaveTextContent('Key saved on this computer');
  });

  it('opens one key form at a time', () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add Anthropic key' }));
    fireEvent.click(screen.getByRole('button', { name: 'Add OpenAI key' }));
    expect(screen.queryByLabelText('Anthropic API key')).not.toBeInTheDocument();
    expect(screen.getByLabelText('OpenAI API key')).toHaveFocus();
  });

  it('keeps a refused key open to correct, and clears the refusal once it changes', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add OpenAI key' }));
    await userEvent.type(screen.getByLabelText('OpenAI API key'), 'sk-wrong');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));

    host.deliver('setup_status', {
      phase: 'error',
      provider: 'openai',
      error: { code: 'invalid_credentials', message: 'The OpenAI API key was rejected.', retryable: false },
    });

    expect(screen.getByTestId('setup-error')).toHaveTextContent('OpenAI rejected this key. Nothing was saved.');
    // The key is still there to correct, and can be resubmitted.
    expect(screen.getByLabelText('OpenAI API key')).toBeEnabled();
    expect(screen.getByLabelText('OpenAI API key')).toHaveValue('sk-wrong');
    expect(screen.getByRole('button', { name: 'Check key' })).toBeEnabled();

    await userEvent.type(screen.getByLabelText('OpenAI API key'), 'x');
    expect(screen.queryByTestId('setup-error')).not.toBeInTheDocument();
  });

  it('keeps a key that could not be checked locked for another try', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add Anthropic key' }));
    await userEvent.type(screen.getByLabelText('Anthropic API key'), 'sk-ant-offline');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    host.deliver('setup_status', {
      phase: 'error',
      provider: 'anthropic',
      error: { code: 'network_error', message: 'The Agent request could not reach the Anthropic service.', retryable: true },
    });

    expect(screen.getByTestId('setup-error')).toHaveTextContent(
      'Couldn’t reach Anthropic to check this key. Nothing was saved. Try again.');
    expect(screen.getByLabelText('Anthropic API key')).toBeDisabled();
    expect(row('anthropic').getByText('No key')).toBeInTheDocument();

    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    expect(host.lastOfType('setup_check_key')!.payload).toEqual({ provider: 'anthropic', apiKey: 'sk-ant-offline' });
  });

  it('says the service is having trouble, and keeps the key for another try, when the check meets an outage', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add Anthropic key' }));
    await userEvent.type(screen.getByLabelText('Anthropic API key'), 'sk-ant-outage');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    host.deliver('setup_status', {
      phase: 'error',
      provider: 'anthropic',
      error: { code: 'provider_unavailable', message: 'The Anthropic service is having trouble right now. Try again later.', retryable: true },
    });

    expect(screen.getByTestId('setup-error')).toHaveTextContent(
      'The Anthropic service is having trouble right now. Try again later. Nothing was saved.');
    expect(screen.getByTestId('setup-error')).not.toHaveTextContent('reach');
    expect(screen.getByLabelText('Anthropic API key')).toBeDisabled();
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    expect(host.lastOfType('setup_check_key')!.payload).toEqual({ provider: 'anthropic', apiKey: 'sk-ant-outage' });
  });

  it('says only that something went wrong when a check ends in an unexpected error', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add OpenAI key' }));
    await userEvent.type(screen.getByLabelText('OpenAI API key'), 'sk-test');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    host.deliver('setup_status', {
      phase: 'error',
      provider: 'openai',
      error: { code: 'unexpected_error', message: 'Something went wrong on our side', retryable: false },
    });

    expect(screen.getByTestId('setup-error')).toHaveTextContent(/^Something went wrong on our side$/);
    expect(row('openai').getByText('No key')).toBeInTheDocument();
  });

  it('abandons a check when the user cancels', async () => {
    openApiKeyScreen();
    fireEvent.click(screen.getByRole('button', { name: 'Add OpenAI key' }));
    await userEvent.type(screen.getByLabelText('OpenAI API key'), 'sk-slow');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    host.deliver('setup_status', { phase: 'checking', provider: 'openai' });

    fireEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(host.lastOfType('setup_cancel')).toBeTruthy();
    expect(screen.queryByLabelText('OpenAI API key')).not.toBeInTheDocument();
  });

  // A stored key: the host sends a hint of it, never the key.
  const savedAnthropic = { provider: 'anthropic', hint: 'sk-ant-…a3F9', rejected: false };

  function openWithKeys(keys: Array<{ provider: string; hint: string; rejected: boolean }>) {
    openApiKeyScreen();
    host.deliver('setup_keys', { keys });
  }

  it('2. key saved: its hint at full contrast, read-only, with Replace and Remove; each provider shows its own', () => {
    openWithKeys([savedAnthropic]);

    expect(screen.getByTestId('agent-key-anthropic-standing')).toHaveTextContent('Key saved on this computer');
    expect(screen.getByTestId('agent-key-anthropic-standing')).toHaveTextContent('sk-ant-…a3F9');
    expect(screen.queryByLabelText('Anthropic API key')).not.toBeInTheDocument();
    expect(row('anthropic').getByRole('button', { name: 'Replace Anthropic key' })).toBeEnabled();
    expect(row('anthropic').getByRole('button', { name: 'Remove Anthropic key' })).toBeEnabled();
    expect(row('anthropic').queryByRole('button', { name: /Add/ })).not.toBeInTheDocument();

    // OpenAI has no key here, so its row offers only Add key.
    expect(row('openai').getByText('No key')).toBeInTheDocument();
    expect(row('openai').queryByRole('button', { name: /Replace|Remove/ })).not.toBeInTheDocument();
  });

  it('3. replacing: an empty focused field, the saved key kept until the new one passes', async () => {
    openWithKeys([savedAnthropic]);
    fireEvent.click(screen.getByRole('button', { name: 'Replace Anthropic key' }));

    const field = screen.getByLabelText('New Anthropic key');
    expect(field).toHaveValue('');
    expect(field).toHaveAttribute('placeholder', 'Paste the new key');
    expect(field).toHaveFocus();
    expect(screen.getByRole('button', { name: 'Check key' })).toBeDisabled();
    expect(row('anthropic').getByText(/until the new key passes/)).toHaveTextContent('Keeps sk-ant-…a3F9 until the new key passes');
    expect(screen.getByTestId('agent-key-anthropic-standing')).toHaveTextContent('sk-ant-…a3F9');

    // Cancel goes back to the saved key without telling the host anything.
    fireEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(screen.queryByLabelText('New Anthropic key')).not.toBeInTheDocument();
    expect(host.received.filter((e) => e.type.startsWith('setup_'))).toHaveLength(0);

    fireEvent.click(screen.getByRole('button', { name: 'Replace Anthropic key' }));
    await userEvent.type(screen.getByLabelText('New Anthropic key'), 'sk-ant-new');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    expect(host.lastOfType('setup_check_key')!.payload).toEqual({ provider: 'anthropic', apiKey: 'sk-ant-new' });
  });

  it('4. checking a replacement: the saved key stays on show, with Checking… and Cancel', async () => {
    openWithKeys([savedAnthropic]);
    fireEvent.click(screen.getByRole('button', { name: 'Replace Anthropic key' }));
    await userEvent.type(screen.getByLabelText('New Anthropic key'), 'sk-ant-new');
    fireEvent.click(screen.getByRole('button', { name: 'Check key' }));
    host.deliver('setup_status', { phase: 'checking', provider: 'anthropic' });

    expect(screen.getByTestId('agent-key-anthropic-standing')).toHaveTextContent('Key saved on this computer');
    expect(screen.getByTestId('agent-key-anthropic-standing')).toHaveTextContent('sk-ant-…a3F9');
    expect(screen.getByText('Checking with Anthropic…')).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: /Replace|Remove/ })).not.toBeInTheDocument();

    // A new key the provider refuses leaves the saved one, and the new one to correct.
    host.deliver('setup_status', {
      phase: 'error',
      provider: 'anthropic',
      error: { code: 'invalid_credentials', message: 'The Anthropic API key was rejected.', retryable: false },
    });
    expect(screen.getByTestId('setup-error')).toHaveTextContent('Anthropic rejected this key. Nothing was saved.');
    expect(screen.getByLabelText('New Anthropic key')).toHaveValue('sk-ant-new');
    expect(row('anthropic').getByText(/until the new key passes/)).toBeInTheDocument();
  });

  it('5. key rejected: says so beside the refused key, with Replace and Remove', () => {
    openWithKeys([{ ...savedAnthropic, rejected: true }]);

    const standing = screen.getByTestId('agent-key-anthropic-standing');
    expect(standing).toHaveTextContent('The provider rejected this key');
    expect(standing).toHaveTextContent('sk-ant-…a3F9');
    expect(standing).toHaveClass('agent-row-status--rejected');
    expect(row('anthropic').getByRole('button', { name: 'Replace Anthropic key' })).toBeEnabled();
    expect(row('anthropic').getByRole('button', { name: 'Remove Anthropic key' })).toBeEnabled();
    expect(row('anthropic').getByText('Replace it with a working key, or remove it.')).toBeInTheDocument();
  });

  it('Remove asks the host to delete the key, and the row follows what the host says is left', () => {
    openWithKeys([savedAnthropic]);
    fireEvent.click(screen.getByRole('button', { name: 'Remove Anthropic key' }));
    expect(host.lastOfType('setup_remove_key')!.payload).toEqual({ provider: 'anthropic' });

    host.deliver('setup_keys', { keys: [] });
    expect(screen.queryByTestId('agent-key-anthropic-standing')).not.toBeInTheDocument();
    expect(row('anthropic').getByRole('button', { name: 'Add Anthropic key' })).toBeEnabled();
  });

  it('opens the local AI tool catalog and connects a file-based client', () => {
    openAgentSection();

    expect(host.lastOfType('mcp_catalog')).toBeTruthy();

    host.deliver('mcp_catalog', {
      helperPresent: true,
      liveUrl: 'http://127.0.0.1:9/mcp',
      tools: [
        { id: 'claude', name: 'Claude Code', detected: false, cli: true, text: 'claude mcp add -- discovery' },
        {
          id: 'cursor',
          name: 'Cursor',
          detected: true,
          cli: false,
          text: '{"mcpServers":{"jusprin":{"command":"/tmp/jusprin-mcp","args":["--discovery","/tmp/mcp.json"]}}}',
          configPath: '/tmp/mcp.json',
        },
      ],
    });
    fireEvent.click(screen.getByRole('button', { name: 'Connect Cursor' }));
    expect(host.lastOfType('mcp_preview')?.payload).toMatchObject({ toolId: 'cursor' });
    host.deliver('mcp_preview', {
      toolId: 'cursor',
      path: '/tmp/mcp.json',
      previous: '{}',
      next: '{"command":"/tmp/jusprin-mcp","args":["--discovery","/tmp/mcp.json"]}',
      root: 'mcpServers',
    });
    expect(screen.getByTestId('setup-local-review')).toBeInTheDocument();
    expect(screen.getByText('/tmp/mcp.json')).toBeInTheDocument();
    expect(screen.queryByText(/http:\/\/127.0.0.1/)).not.toBeInTheDocument();
    // The screen asks permission, and promises the backup before the user
    // commits rather than after.
    expect(screen.getByText(/Allow this AI tool to read and change the open project/)).toBeInTheDocument();
    expect(screen.getByText(/The existing file is backed up first/)).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Connect' }));
    expect(host.lastOfType('mcp_connect')?.payload).toMatchObject({ toolId: 'cursor' });
    host.deliver('mcp_status', { phase: 'writing', toolId: 'cursor' });
    expect(screen.getByTestId('setup-local-saving')).toBeInTheDocument();
    expect(screen.getByText(/Can’t be stopped once started/)).toBeInTheDocument();
    host.deliver('mcp_status', { phase: 'saved', toolId: 'cursor', backup: '/tmp/mcp.json.bak' });
    expect(screen.getByTestId('setup-local-saved')).toBeInTheDocument();
    expect(screen.getByText(/Backup:/)).toBeInTheDocument();
    // The two operational facts reach the config-file branch, which never
    // sees the prepare screen's footnote.
    expect(screen.getByText(/Keep JusPrin open while Cursor uses it/)).toBeInTheDocument();
    expect(screen.getByText(/won’t need to set this up again/)).toBeInTheDocument();
  });

  it('lists each AI tool as a row with its own Connect…, and looks again on request', () => {
    openToolCatalog();
    const claude = within(screen.getByTestId('agent-tool-claude'));
    expect(claude.getByText('Not found on this computer')).toBeInTheDocument();
    expect(within(screen.getByTestId('agent-tool-cursor')).getByText('Found on this computer')).toBeInTheDocument();
    expect(screen.queryByRole('radio')).not.toBeInTheDocument();
    // A tool that was not found can still be connected.
    expect(claude.getByRole('button', { name: 'Connect Claude Code' })).toBeEnabled();

    const scans = host.received.filter((e) => e.type === 'mcp_catalog').length;
    fireEvent.click(screen.getByRole('button', { name: 'Look again' }));
    expect(host.received.filter((e) => e.type === 'mcp_catalog')).toHaveLength(scans + 1);
  });

  it('copies a CLI command instead of embedding a loopback URL', async () => {
    const writeText = vi.fn().mockResolvedValue(undefined);
    Object.assign(navigator, { clipboard: { writeText } });

    openAgentSection();
    host.deliver('mcp_catalog', {
      helperPresent: true,
      tools: [
        {
          id: 'claude',
          name: 'Claude Code',
          detected: true,
          cli: true,
          text: "claude mcp add --scope user --transport stdio jusprin -- '/tmp/jusprin-mcp' --discovery '/tmp/mcp.json'",
        },
      ],
    });
    fireEvent.click(screen.getByRole('button', { name: 'Connect Claude Code' }));
    expect(screen.getByTestId('setup-local-prepare')).toBeInTheDocument();
    expect(screen.getByText(/--discovery/)).toBeInTheDocument();
    // A user running the command by hand is told what to do with it.
    expect(screen.getByText('Running it yourself? Paste it in a terminal, then restart Claude Code.')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Copy' }));
    expect(writeText).toHaveBeenCalled();
    expect(await screen.findByRole('button', { name: 'Copied' })).toBeInTheDocument();
    expect(screen.getByTestId('setup-local-prepare')).toBeInTheDocument();
  });

  it('says there is no JusPrin entry yet instead of rendering a serialised null', () => {
    openToolCatalog();
    fireEvent.click(screen.getByRole('button', { name: 'Connect Cursor' }));
    // The host omits `previous` when the file holds no JusPrin entry — which
    // is what every user sees the first time, on the screen where they grant
    // an external tool access to their project.
    host.deliver('mcp_preview', {
      toolId: 'cursor',
      path: '/tmp/mcp.json',
      next: '{"command":"/tmp/jusprin-mcp"}',
      root: 'mcpServers',
    });

    const review = screen.getByTestId('setup-local-review');
    expect(review).toBeInTheDocument();
    expect(review).not.toHaveTextContent('null');
    expect(screen.getByText('No JusPrin entry yet — this adds one.')).toBeInTheDocument();
    // The new entry is still shown.
    expect(review).toHaveTextContent('"command"');
  });

  it('reports a failed write on the review screen without discarding the diff', () => {
    openCursorReview();
    fireEvent.click(screen.getByRole('button', { name: 'Connect' }));
    // The host reports the write starting before it reports the failure.
    host.deliver('mcp_status', { phase: 'writing', toolId: 'cursor' });
    host.deliver('mcp_status', {
      phase: 'error',
      toolId: 'cursor',
      error: { code: 'write_failed', message: 'Permission denied', retryable: true },
    });

    // The user stays where they were, still looking at the change.
    expect(screen.getByTestId('setup-local-review')).toBeInTheDocument();
    expect(screen.getByTestId('setup-local-review')).toHaveTextContent('"command"');
    expect(screen.getByTestId('setup-local-error')).toHaveTextContent('Can’t write /tmp/mcp.json.');
    expect(screen.getByRole('button', { name: 'Connect' })).toBeInTheDocument();

    // The file the user has to go and look at can be revealed, by tool id.
    fireEvent.click(screen.getByRole('button', { name: 'Show file' }));
    expect(host.lastOfType('reveal_path')?.payload).toMatchObject({ toolId: 'cursor' });
  });

  it('reports a missing client on the prepare screen without discarding the command', () => {
    openToolCatalog();
    fireEvent.click(screen.getByRole('button', { name: 'Connect Claude Code' }));
    fireEvent.click(screen.getByRole('button', { name: 'Connect…' }));
    // The host reports the write starting before it reports the failure.
    host.deliver('mcp_status', { phase: 'writing', toolId: 'claude' });
    host.deliver('mcp_status', {
      phase: 'error',
      toolId: 'claude',
      error: { code: 'cli_missing', message: 'not installed', retryable: true },
    });

    expect(screen.getByTestId('setup-local-prepare')).toBeInTheDocument();
    expect(screen.getByText(/--discovery/)).toBeInTheDocument();
    const banner = screen.getByTestId('setup-local-error');
    expect(banner).toHaveTextContent('Claude Code isn’t installed.');
    // The way out for this one is to take the command away and run it later.
    expect(within(banner).getByRole('button', { name: 'Copy' })).toBeInTheDocument();
    // Nothing to reveal here, and no raw output to unfold.
    expect(screen.queryByRole('button', { name: 'Show file' })).not.toBeInTheDocument();
    expect(screen.queryByRole('button', { name: /Technical output/ })).not.toBeInTheDocument();
  });

  it('says what to do when the client\'s own setup command fails', () => {
    const writeText = vi.fn().mockResolvedValue(undefined);
    Object.assign(navigator, { clipboard: { writeText } });
    openToolCatalog();
    fireEvent.click(screen.getByRole('button', { name: 'Connect Claude Code' }));
    fireEvent.click(screen.getByRole('button', { name: 'Connect…' }));
    host.deliver('mcp_status', { phase: 'writing', toolId: 'claude' });
    // The host sends the command's own output as both the message and the
    // diagnostic, as it does for a command that could not start and for one
    // that exited with an error.
    const output = 'Client CLI exited with code 1.\nerror: already exists';
    host.deliver('mcp_status', {
      phase: 'error',
      toolId: 'claude',
      error: { code: 'command_failed', message: output, retryable: true },
      diagnostic: output,
    });

    expect(screen.getByTestId('setup-local-prepare')).toBeInTheDocument();
    const banner = screen.getByTestId('setup-local-error');
    expect(banner).toHaveTextContent('The setup command failed.');
    // The one way out: run the command by hand.
    expect(banner).toHaveTextContent('Copy the command and run it yourself.');
    expect(banner).not.toHaveTextContent('Client CLI');
    fireEvent.click(within(banner).getByRole('button', { name: 'Copy' }));
    expect(writeText).toHaveBeenCalled();
    // The command's output stays under Technical output.
    expect(screen.getByRole('button', { name: /Technical output/ })).toBeInTheDocument();
  });

  it('offers a fresh look at a file that changed under the review', () => {
    openCursorReview();
    fireEvent.click(screen.getByRole('button', { name: 'Connect' }));
    // The host reports the write starting before it reports the failure.
    host.deliver('mcp_status', { phase: 'writing', toolId: 'cursor' });
    host.deliver('mcp_status', {
      phase: 'error',
      toolId: 'cursor',
      error: { code: 'stale_preview', message: 'changed after the preview', retryable: true },
    });
    expect(screen.getByTestId('setup-local-error')).toHaveTextContent('The file changed since you reviewed it.');

    fireEvent.click(screen.getByRole('button', { name: 'Review again' }));
    expect(host.lastOfType('mcp_preview')?.payload).toMatchObject({ toolId: 'cursor' });
    expect(screen.queryByTestId('setup-local-error')).not.toBeInTheDocument();
  });

  it('keeps the raw output of a timed-out command behind a disclosure', () => {
    openToolCatalog();
    fireEvent.click(screen.getByRole('button', { name: 'Connect Claude Code' }));
    fireEvent.click(screen.getByRole('button', { name: 'Connect…' }));
    // The host reports the write starting before it reports the failure.
    host.deliver('mcp_status', { phase: 'writing', toolId: 'claude' });
    host.deliver('mcp_status', {
      phase: 'error',
      toolId: 'claude',
      diagnostic: 'claude: the command timed out after 30s',
      error: { code: 'timeout', message: 'the command timed out after 30s', retryable: true },
    });

    expect(screen.getByTestId('setup-local-error')).toHaveTextContent('Timed out.');
    expect(screen.queryByText(/timed out after 30s/)).not.toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: /Technical output/ }));
    expect(screen.getByText(/timed out after 30s/)).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Show file' }));
    expect(host.lastOfType('reveal_path')?.payload).toMatchObject({ toolId: 'claude' });
  });

  it('shows raw command output once, behind the disclosure rather than as the body', () => {
    openToolCatalog();
    fireEvent.click(screen.getByRole('button', { name: 'Connect Claude Code' }));
    fireEvent.click(screen.getByRole('button', { name: 'Connect…' }));
    // A failed CLI reports the same text through both fields. The banner is
    // the title alone; the raw text belongs in the disclosure.
    host.deliver('mcp_status', {
      phase: 'error',
      toolId: 'claude',
      diagnostic: 'exit 1: no such command',
      error: { code: 'command_failed', message: 'exit 1: no such command', retryable: true },
    });

    expect(screen.getByTestId('setup-local-error')).toHaveTextContent('The setup command failed.');
    expect(screen.getByTestId('setup-local-error')).not.toHaveTextContent('no such command');
    fireEvent.click(screen.getByRole('button', { name: /Technical output/ }));
    expect(screen.getByText('exit 1: no such command')).toBeInTheDocument();
  });

  it('drops a stale error when the user picks a different tool', () => {
    openToolCatalog();
    fireEvent.click(screen.getByRole('button', { name: 'Connect Claude Code' }));
    fireEvent.click(screen.getByRole('button', { name: 'Connect…' }));
    // The host reports the write starting before it reports the failure.
    host.deliver('mcp_status', { phase: 'writing', toolId: 'claude' });
    host.deliver('mcp_status', {
      phase: 'error',
      toolId: 'claude',
      error: { code: 'cli_missing', message: 'not installed', retryable: true },
    });
    expect(screen.getByTestId('setup-local-error')).toBeInTheDocument();

    // The banner must not follow the user onto a screen it no longer applies to.
    fireEvent.click(screen.getByRole('button', { name: 'Back to setup options' }));
    fireEvent.click(screen.getByRole('button', { name: 'Connect Cursor' }));
    host.deliver('mcp_preview', {
      toolId: 'cursor',
      path: '/tmp/mcp.json',
      previous: '{}',
      next: '{"command":"/tmp/jusprin-mcp"}',
      root: 'mcpServers',
    });
    expect(screen.getByTestId('setup-local-review')).toBeInTheDocument();
    expect(screen.queryByTestId('setup-local-error')).not.toBeInTheDocument();
  });
});
