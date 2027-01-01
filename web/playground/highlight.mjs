// Colours for BunnyHopper source, after tools/vscode/syntaxes/bhop.tmLanguage.json.

const RULES = [
  ['c', /\/\/[^\n]*|\/\*[\s\S]*?(?:\*\/|$)/],
  ['s', /\br(#*)"[\s\S]*?(?:"\1|$)|(?:\b[bc])?"(?:\\.|[^"\\\n])*"?|(?:\bb)?'(?:\\(?:u\{[^}]*\}|.[^']*)|[^'\\\n])'/],
  ['a', /@[A-Za-z_][\w.]*/],
  ['n', /\b0x[\da-fA-F_]+\b|\b0[ob][\d_]+\b|\b\d[\d_]*(?:\.\d[\d_]*)?(?:[eE][+-]?\d+)?\b/],
  ['k', /\b(?:if|else|match|select|for|in|parallel|while|break|continue|defer|do|errdefer|return|scope|spawn|catch|fail|try|import|const|enum|fn|interface|let|struct|type|union|var|distinct|dyn|extern|hermetic|move|mut|pub|pure|shared|unsafe|kernel|as|is|not|assert|true|false|null|self)\b/],
  ['t', /\b(?:Self|bool|char|str|cstr|void|never|[iu]size|[iu](?:8|16|32|64|128)|b?f16|f32|f64|c32|c64|vec|mat|complex|c_\w+|[A-Z]\w*)\b/],
];
// Back-references in a joined pattern count from its start.
const JOINED = new RegExp(RULES.map(([, r]) => `(${r.source.replace('\\1', '\\3')})`).join('|'), 'g');
const GROUP = [1, 2, 4, 5, 6, 7];
const escape = (s) => s.replace(/&/g, '&amp;').replace(/</g, '&lt;');

export function paint(source) {
  let html = '', at = 0;
  for (const m of source.matchAll(JOINED)) {
    const i = GROUP.findIndex((g) => m[g] !== undefined);
    html += escape(source.slice(at, m.index)) + `<span class="${RULES[i][0]}">${escape(m[0])}</span>`;
    at = m.index + m[0].length;
  }
  return html + escape(source.slice(at));
}
