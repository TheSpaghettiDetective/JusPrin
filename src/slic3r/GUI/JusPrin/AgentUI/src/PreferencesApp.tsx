// The Agent page in its Preferences mode (?panel=preferences): JusPrin's
// Preferences window. It speaks the same bridge as the Agent panel, so its
// key checks and AI tool connections run on the same host code, and adds one
// message of its own, preferences_action.

import { useEffect, useMemo, useReducer } from 'react';
import { t } from '@lingui/core/macro';
import { BridgeClient, Transport } from './bridge/client';
import { initialState, reducer } from './state/store';
import { applyAppearance } from './tokens';
import { BridgeErrorPane, ConnectingPane } from './components/Panels';
import { Preferences, PreferencesActions } from './components/Preferences';
import { accountSignInActions } from './components/AgentConnection';

// The guide's section on a local model's tools and context, as the guide is
// published on GitHub.
const LOCAL_MODEL_HELP =
  'https://github.com/TheSpaghettiDetective/JusPrin/blob/main/docs/guide/ai-chats-and-account.md#use-a-model-on-this-computer';

export function PreferencesApp({ getTransport }: { getTransport: () => Transport | null }) {
  const [state, dispatch] = useReducer(reducer, initialState);

  const client = useMemo(
    () =>
      new BridgeClient({
        getTransport,
        onConnectionChange: (connection, detail) => dispatch({ kind: 'connection', state: connection, detail }),
        onEnvelope: (envelope) => dispatch({ kind: 'host', envelope }),
      }),
    // The transport is fixed for the lifetime of the page.
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [],
  );

  useEffect(() => {
    client.start();
  }, [client]);

  useEffect(() => {
    applyAppearance(state.appearance);
  }, [state.appearance]);

  // Coming back from the browser, where credits may have been bought.
  useEffect(() => {
    const refresh = () => client.send('refresh_account', {});
    window.addEventListener('focus', refresh);
    return () => window.removeEventListener('focus', refresh);
  }, [client]);

  // A window opened for one task closes itself once it is done.
  const closeWhenDone = Boolean(state.preferences?.closeWhenDone);
  const finish = (done: 'key' | 'tool') => client.send('shell_action', { action: 'close', done });
  useEffect(() => {
    // A local model that passes its check counts as a key that passes.
    if (closeWhenDone && (state.setup.phase === 'verified' || state.localSetup.phase === 'verified')) finish('key');
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [closeWhenDone, state.setup.phase, state.localSetup.phase]);

  const actions = useMemo<PreferencesActions>(
    () => ({
      set: (name, value) => client.send('preferences_action', { action: 'set', name, value }),
      run: (action, details) => client.send('preferences_action', { ...details, action }),
      checkKey: (provider, apiKey) => client.send('setup_check_key', { provider, apiKey }),
      cancelCheck: () => client.send('setup_cancel', {}),
      removeKey: (provider) => client.send('setup_remove_key', { provider }),
      refreshTools: () => client.send('mcp_catalog', {}),
      previewTool: (toolId) => client.send('mcp_preview', { toolId }),
      connectTool: (toolId) => client.send('mcp_connect', { toolId }),
      revealTool: (toolId) => client.send('reveal_path', { toolId }),
      signIn: accountSignInActions((type, payload) => client.send(type, payload)),
      openServerPage: (page) => client.send('shell_action', { action: 'open_server_page', page, from: 'account' }),
      deleteAccount: () => client.send('delete_account', {}),
      refreshAccountBox: () => client.send('refresh_account_box', {}),
      refreshAccount: () => client.send('refresh_account', {}),
      findLocalModels: (address) => client.send('local_find', { address }),
      checkLocalModel: (model, maxOutputTokens) =>
        client.send('local_check', maxOutputTokens === undefined ? { model } : { model, maxOutputTokens }),
      cancelLocal: () => client.send('local_cancel', {}),
      removeLocalModel: () => client.send('local_remove', {}),
      openLocalHelp: () => client.send('shell_action', { action: 'open_link', url: LOCAL_MODEL_HELP }),
    }),
    [client],
  );

  if (state.connection !== 'connected' && state.connection !== 'connecting') {
    return (
      <div className="app">
        <BridgeErrorPane title={t`Preferences could not reach JusPrin`} detail={state.connectionDetail}
          diagnostics={state.diagnostics} onRetry={() => client.retry()} />
      </div>
    );
  }
  if (!state.preferences) return <div className="app"><ConnectingPane /></div>;

  return (
    <div className="app app--preferences">
      <Preferences
        preferences={state.preferences}
        setup={state.setup}
        savedKeys={state.savedKeys}
        localModel={state.localModel}
        localSetup={state.localSetup}
        account={state.account}
        creditAccount={state.creditAccount}
        accountBox={state.accountBox}
        accountDeleted={state.accountDeleted}
        modelCatalog={state.modelCatalog}
        mcpCatalog={state.mcpCatalog}
        mcpPreview={state.mcpPreview}
        mcpStatus={state.mcpStatus}
        actions={actions}
        onToolDone={closeWhenDone ? () => finish('tool') : undefined}
      />
    </div>
  );
}
