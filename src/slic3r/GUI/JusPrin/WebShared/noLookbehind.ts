// The pages run in the system's web view. JusPrin's Mac release runs on
// macOS 12, whose web view refuses a regular expression with lookbehind,
// (?<= or (?<!, unless Safari 16.4 or later is installed. Vite turns such a
// literal into `new RegExp(...)`, so the page loads and then throws the first
// time that code runs: on macOS 12.7.6 the AI panel went blank
// (JUSPRIN-APP-38). The build refuses any lookbehind left in the bundle,
// ours or a dependency's. For this, AgentUI's package.json pins
// mdast-util-gfm-autolink-literal (remark-gfm's email links) to 2.0.0: 2.0.1
// and later find email addresses with lookbehind.
import type { Plugin } from 'vite';

export function noLookbehind(): Plugin {
  return {
    name: 'jusprin-no-lookbehind',
    generateBundle(_, bundle) {
      for (const [file, output] of Object.entries(bundle)) {
        const code = output.type === 'chunk' ? output.code : String(output.source);
        const found = [...code.matchAll(/\(\?<[=!]/g)].map((match) => code.slice(Math.max(0, match.index - 60), match.index + 60));
        if (found.length > 0) {
          this.error(`${file} holds a regular expression with lookbehind, which macOS 12's web view refuses:\n${found.join('\n')}`);
        }
      }
    },
  };
}
