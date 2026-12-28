// Exact decimal conversions between text and floating point, with the
// rounding C requires. JavaScript's own formatters break ties upward and
// know only one rounding direction, so the hard cases use BigInt.

const scratch = new DataView(new ArrayBuffer(8));

export function doubleBits(x) { scratch.setFloat64(0, x); return scratch.getBigUint64(0); }
export function bitsDouble(b) { scratch.setBigUint64(0, BigInt.asUintN(64, b)); return scratch.getFloat64(0); }

/** Finite |x| as m * 2^e with integer m. */
function split(x) {
  const bits = doubleBits(x) & 0x7fffffffffffffffn;
  const e = Number(bits >> 52n);
  const frac = bits & 0xfffffffffffffn;
  return e === 0 ? [frac, -1074] : [frac | 0x10000000000000n, e - 1075];
}

function divRoundEven(n, d) {
  const q = n / d;
  const twice = (n % d) * 2n;
  return twice > d || (twice === d && (q & 1n) === 1n) ? q + 1n : q;
}

/** round(|x| * 10^k), ties to even. */
function scaled(x, k) {
  const [m, e] = split(x);
  let n = m, d = 1n;
  if (e >= 0) n <<= BigInt(e); else d <<= BigInt(-e);
  if (k >= 0) n *= 10n ** BigInt(k); else d *= 10n ** BigInt(-k);
  return divRoundEven(n, d);
}

function fixed(x, prec, alt) {
  let s = scaled(x, prec).toString();
  if (prec === 0) return alt ? s + '.' : s;
  s = s.padStart(prec + 1, '0');
  return s.slice(0, -prec) + '.' + s.slice(-prec);
}

/** [digits, exponent] with prec + 1 significant digits. */
function expDigits(x, prec) {
  if (x === 0) return ['0'.repeat(prec + 1), 0];
  let e = Number(Math.abs(x).toExponential(0).split('e')[1]);
  for (;;) {
    const s = scaled(x, prec - e).toString();
    if (s.length === prec + 1) return [s, e];
    e += s.length - (prec + 1);
  }
}

function exponential(x, prec, alt) {
  const [d, e] = expDigits(x, prec);
  const exp = (e < 0 ? '-' : '+') + String(Math.abs(e)).padStart(2, '0');
  return d[0] + (prec > 0 ? '.' + d.slice(1) : alt ? '.' : '') + 'e' + exp;
}

function general(x, precIn, alt) {
  const prec = precIn === 0 ? 1 : precIn;
  const [, e] = expDigits(x, prec - 1);
  let s = e < -4 || e >= prec ? exponential(x, prec - 1, alt) : fixed(x, prec - 1 - e, alt);
  if (!alt && s.includes('.')) {
    const [mant, exp] = s.split('e');
    s = mant.replace(/\.?0+$/, '') + (exp === undefined ? '' : 'e' + exp);
  }
  return s;
}

/** C printf. `next()` yields the next variadic word as a BigInt; `cstring(p)` reads text. */
export function cFormat(format, next, cstring) {
  return format.replace(/%([-+ #0]*)(\*|\d+)?(?:\.(\*|\d+)?)?(?:hh|h|ll|l|z|j|t)?([diuxXcsfFeEgGp%])/g, (all, flagText, w, p, conv) => {
    if (conv === '%') return '%';
    let flags = flagText;
    let width = w === '*' ? Number(BigInt.asIntN(32, next())) : Number(w ?? 0);
    if (width < 0) { flags += '-'; width = -width; }
    const hasPrec = /\./.test(all);
    let prec = p === '*' ? Number(BigInt.asIntN(32, next())) : hasPrec ? Number(p ?? 0) : -1;
    const long = /(ll|l|z|j|t)[a-zA-Z]$/.test(all);
    let sign = '', prefix = '', body, numeric = true;
    // A precision says how many digits an integer has: none for 0 with precision 0.
    const digits = (v, base) => (v === 0n && prec === 0 ? '' : v.toString(base).padStart(prec, '0'));
    if (prec >= 0 && 'diuxXp'.includes(conv)) flags = flags.replaceAll('0', '');
    if ('di'.includes(conv)) {
      const v = BigInt.asIntN(long ? 64 : 32, next());
      sign = v < 0n ? '-' : '';
      body = digits(v < 0n ? -v : v, 10);
    } else if ('uxXp'.includes(conv)) {
      const v = BigInt.asUintN(long || conv === 'p' ? 64 : 32, next());
      body = digits(v, conv === 'u' ? 10 : 16);
      if (conv === 'X') body = body.toUpperCase();
      if (conv === 'p' || (flags.includes('#') && conv !== 'u' && v !== 0n)) prefix = conv === 'X' ? '0X' : '0x';
    } else if (conv === 'c') {
      body = String.fromCharCode(Number(next() & 0xffn)); numeric = false;
    } else if (conv === 's') {
      body = cstring(next()); numeric = false;
      if (prec >= 0) body = body.slice(0, prec);
    } else {
      const x = bitsDouble(next());
      if (doubleBits(x) >> 63n && !Number.isNaN(x)) sign = '-';
      if (!Number.isFinite(x)) { body = Number.isNaN(x) ? 'nan' : 'inf'; flags = flags.replaceAll('0', ''); }
      else {
        if (prec < 0) prec = 6;
        const alt = flags.includes('#');
        const c = conv.toLowerCase();
        body = c === 'f' ? fixed(x, prec, alt) : c === 'e' ? exponential(x, prec, alt) : general(x, prec, alt);
      }
      if (conv < 'a') body = body.toUpperCase();
    }
    if (numeric && !sign && !'uxXp'.includes(conv)) sign = flags.includes('+') ? '+' : flags.includes(' ') ? ' ' : '';
    sign += prefix;
    const pad = width - sign.length - body.length;
    if (pad <= 0) return sign + body;
    if (flags.includes('-')) return sign + body + ' '.repeat(pad);
    if (numeric && flags.includes('0')) return sign + '0'.repeat(pad) + body;
    return ' '.repeat(pad) + sign + body;
  });
}

const DECIMAL = /^[ \t\n\r\v\f]*([+-]?)(?:(inf(?:inity)?)|(nan)|(\d*)(?:\.(\d*))?(?:[eE]([+-]?\d+))?)/i;

/** Sign of (decimal digits * 10^exp) - |x|. */
function compareDecimal(digits, exp, x) {
  let a = digits, b = 1n;
  if (exp >= 0) a *= 10n ** BigInt(exp); else b *= 10n ** BigInt(-exp);
  const [m, e] = split(x);
  let c = m * b;
  if (e >= 0) c <<= BigInt(e); else a <<= BigInt(-e);
  return a < c ? -1 : a > c ? 1 : 0;
}

const HEX = /^[ \t\n\r\v\f]*([+-]?)0x(?=\.?[0-9a-f])([0-9a-f]*)(?:\.([0-9a-f]*))?(?:p([+-]?\d+))?/i;

/** m * 2^e in the precision asked for: [magnitude, whether it was out of range]. */
function roundBinary(m, e, neg, single, mode) {
  if (m === 0n) return [0, false];
  const [precision, least, limit] = single ? [24, -149, 2 ** 127 * 2] : [53, -1074, Infinity];
  const bits = m.toString(2).length;
  const drop = Math.max(0, bits - precision, least - e);
  const d = BigInt(Math.min(drop, bits + 2)); // further down nothing changes
  const rest = m & ((1n << d) - 1n), half = d > 0n ? 1n << (d - 1n) : 0n;
  let q = m >> d;
  const away = (mode === 'up') !== neg;
  if (rest > 0n && (mode === 'nearest' ? rest > half || (rest === half && (q & 1n) === 1n) : away)) q += 1n;
  const x = Number(q) * 2 ** (e + drop);
  if (x >= limit) return [mode === 'nearest' || away ? Infinity : single ? 2 ** 128 - 2 ** 104 : Number.MAX_VALUE, true];
  return [x, rest > 0n && x < (single ? 2 ** -126 : 2 ** -1022)];
}

/**
 * C strtod / strtof. `mode` is 'nearest', 'down' or 'up'.
 * Returns [value, characters consumed, whether errno becomes ERANGE].
 */
export function parseFloatC(text, { single = false, mode = 'nearest' } = {}) {
  const hex = HEX.exec(text);
  if (hex) {
    const [all, sign, int, frac = '', power = '0'] = hex;
    const e = Math.max(-1e6, Math.min(1e6, Number(power))) - 4 * frac.length;
    const [x, range] = roundBinary(BigInt('0x' + int + frac), e, sign === '-', single, mode);
    return [sign === '-' ? -x : x, all.length, range];
  }
  const m = DECIMAL.exec(text);
  if (!m) return [0, 0];
  const neg = m[1] === '-';
  if (m[2]) return [neg ? -Infinity : Infinity, m[0].length];
  if (m[3]) return [NaN, m[0].length];
  const int = m[4] ?? '', frac = m[5] ?? '';
  if (int === '' && frac === '') return [0, 0];
  let x = Number(`${int || '0'}.${frac || '0'}e${m[6] ?? 0}`);
  const digits = BigInt(int + frac);
  // Far outside the range of a double the comparison is already decided.
  const exp = Math.max(-5000, Math.min(5000, Number(m[6] ?? 0))) - frac.length;
  if (single && Number.isFinite(x) && x !== 0) {
    const near = Math.fround(x);
    if (near !== x && Number.isFinite(near)) {
      // `x` may sit exactly between two floats because it was rounded itself.
      const f = new Float32Array([near]), i = new Uint32Array(f.buffer);
      i[0] += near < x ? 1 : -1;
      if ((near + f[0]) / 2 === x) {
        const c = compareDecimal(digits, exp, x);
        x = c === 0 ? near : c > 0 ? Math.max(near, f[0]) : Math.min(near, f[0]);
      } else x = near;
    } else x = near;
  }
  if (mode !== 'nearest' && digits !== 0n) {
    const away = (mode === 'up') !== neg; // direction of the magnitude
    if (!Number.isFinite(x)) { if (!away) x = Number.MAX_VALUE; }
    else {
      const c = compareDecimal(digits, exp, x);
      if (c > 0 && away) x = bitsDouble(doubleBits(x) + 1n);
      if (c < 0 && !away) x = bitsDouble(doubleBits(x) - 1n);
    }
  }
  const tiny = x < (single ? 2 ** -126 : 2 ** -1022);
  const range = digits !== 0n && (!Number.isFinite(x) || (tiny && compareDecimal(digits, exp, x) !== 0));
  return [neg ? -x : x, m[0].length, range];
}
