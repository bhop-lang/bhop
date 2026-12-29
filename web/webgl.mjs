// WebGL 2 for BunnyHopper programs: the functions of OpenGL ES 3.0 that
// `pkg/webgl` calls, on a canvas of the page or an OffscreenCanvas in a worker.
//
//   const screen = webgl(canvas);
//   const program = await load(fetch('app.wasm'), screen);
//   await program.run();

const n = Number;

/** Functions whose arguments are all numbers: `glViewport` is `gl.viewport`. */
const PLAIN = ['activeTexture', 'blendColor', 'blendEquation', 'blendEquationSeparate', 'blendFunc', 'blendFuncSeparate',
  'blitFramebuffer', 'checkFramebufferStatus', 'clear', 'clearColor', 'clearStencil', 'colorMask', 'copyTexSubImage2D', 'cullFace',
  'depthFunc', 'depthMask', 'disable', 'disableVertexAttribArray', 'drawArrays', 'drawArraysInstanced', 'enable',
  'enableVertexAttribArray', 'finish', 'flush', 'frontFace', 'generateMipmap', 'getError', 'hint', 'lineWidth', 'pixelStorei',
  'polygonOffset', 'readBuffer', 'renderbufferStorage', 'renderbufferStorageMultisample', 'sampleCoverage', 'scissor',
  'stencilFunc', 'stencilFuncSeparate', 'stencilMask', 'stencilMaskSeparate', 'stencilOp', 'stencilOpSeparate', 'texParameterf',
  'texParameteri', 'texStorage2D', 'texStorage3D', 'vertexAttrib4f', 'vertexAttribDivisor', 'viewport'];
const KINDS = ['Buffer', 'Framebuffer', 'Renderbuffer', 'Texture', 'VertexArray'];

/** The view that WebGL wants for pixels of a type. */
const PIXELS = {
  0x1400: Int8Array, 0x1401: Uint8Array, 0x1402: Int16Array, 0x1403: Uint16Array, 0x1404: Int32Array, 0x1405: Uint32Array,
  0x1406: Float32Array, 0x140b: Uint16Array, 0x8033: Uint16Array, 0x8034: Uint16Array, 0x8363: Uint16Array,
  0x84fa: Uint32Array, 0x8368: Uint32Array, 0x8c3b: Uint32Array, 0x8c3e: Uint32Array,
};

function glImports(gl, program) {
  // OpenGL has numbers where WebGL has objects. 0 stands for none.
  const things = [null];
  const add = (thing) => { if (!thing) return 0; things.push(thing); return things.length - 1; };
  const locations = new Map(); // program -> name -> number
  const view = (Type, p, length) => new Type(program.memory.buffer, n(p), length);
  const words = (p, count) => view(Uint32Array, p, count);
  const pixels = (type, p) => (p === 0n ? null : view(PIXELS[type] ?? Uint8Array, p));
  const report = (log, max, length, out) => {
    const bytes = new TextEncoder().encode(log ?? '').subarray(0, Math.max(0, max - 1));
    if (max > 0) { program.bytes(out, bytes.length).set(bytes); program.bytes(out, max)[bytes.length] = 0; }
    if (length !== 0n) words(length, 1)[0] = bytes.length;
  };
  const env = {};
  for (const name of PLAIN) env['gl' + name[0].toUpperCase() + name.slice(1)] = (...args) => gl[name](...args);
  for (const kind of KINDS) {
    env[`glGen${kind}s`] = (count, out) => { const ids = Array.from({ length: count }, () => add(gl['create' + kind]())); words(out, count).set(ids); };
    env[`glDelete${kind}s`] = (count, ids) => { for (const id of words(ids, count)) { gl['delete' + kind](things[id]); things[id] = null; } };
  }
  for (const size of [1, 2, 3, 4]) {
    for (const [letter, Type] of [['f', Float32Array], ['i', Int32Array], ['ui', Uint32Array]]) {
      env[`glUniform${size}${letter}`] = (at, ...v) => gl[`uniform${size}${letter}`](things[at] ?? null, ...v);
      env[`glUniform${size}${letter}v`] = (at, count, p) => gl[`uniform${size}${letter}v`](things[at] ?? null, view(Type, p, count * size));
    }
    if (size > 1) env[`glUniformMatrix${size}fv`] = (at, count, turn, p) => gl[`uniformMatrix${size}fv`](things[at] ?? null, !!turn, view(Float32Array, p, count * size * size));
  }
  return Object.assign(env, {
    glClearDepthf: (d) => gl.clearDepth(d),
    glDepthRangef: (near, far) => gl.depthRange(near, far),
    glBindBuffer: (target, id) => gl.bindBuffer(target, things[id]),
    glBindBufferBase: (target, i, id) => gl.bindBufferBase(target, i, things[id]),
    glBindFramebuffer: (target, id) => gl.bindFramebuffer(target, things[id]),
    glBindRenderbuffer: (target, id) => gl.bindRenderbuffer(target, things[id]),
    glBindTexture: (target, id) => gl.bindTexture(target, things[id]),
    glBindVertexArray: (id) => gl.bindVertexArray(things[id]),
    glFramebufferTexture2D: (target, at, kind, id, level) => gl.framebufferTexture2D(target, at, kind, things[id], level),
    glFramebufferTextureLayer: (target, at, id, level, layer) => gl.framebufferTextureLayer(target, at, things[id], level, layer),
    glFramebufferRenderbuffer: (target, at, kind, id) => gl.framebufferRenderbuffer(target, at, kind, things[id]),
    glDrawBuffers: (count, p) => gl.drawBuffers([...words(p, count)]),
    glGetIntegerv: (what, out) => { words(out, 1)[0] = n(gl.getParameter(what)); },

    glCreateShader: (type) => add(gl.createShader(type)),
    glDeleteShader: (id) => { gl.deleteShader(things[id]); things[id] = null; },
    glShaderSource: (id, count, texts, lengths) => {
      const at = view(BigUint64Array, texts, count), size = lengths === 0n ? [] : view(Int32Array, lengths, count);
      gl.shaderSource(things[id], [...at].map((p, i) => (size[i] >= 0 ? program.text(p, size[i]) : program.cstring(p))).join(''));
    },
    glCompileShader: (id) => gl.compileShader(things[id]),
    glGetShaderiv: (id, what, out) => { words(out, 1)[0] = n(gl.getShaderParameter(things[id], what)); },
    glGetShaderInfoLog: (id, max, length, out) => report(gl.getShaderInfoLog(things[id]), max, length, out),
    glCreateProgram: () => add(gl.createProgram()),
    glDeleteProgram: (id) => { gl.deleteProgram(things[id]); things[id] = null; locations.delete(id); },
    glAttachShader: (id, shader) => gl.attachShader(things[id], things[shader]),
    glBindAttribLocation: (id, at, name) => gl.bindAttribLocation(things[id], at, program.cstring(name)),
    glLinkProgram: (id) => { gl.linkProgram(things[id]); locations.delete(id); },
    glGetProgramiv: (id, what, out) => { words(out, 1)[0] = n(gl.getProgramParameter(things[id], what)); },
    glGetProgramInfoLog: (id, max, length, out) => report(gl.getProgramInfoLog(things[id]), max, length, out),
    glUseProgram: (id) => gl.useProgram(things[id]),
    glGetAttribLocation: (id, name) => gl.getAttribLocation(things[id], program.cstring(name)),
    glGetUniformLocation: (id, name) => {
      if (!locations.has(id)) locations.set(id, new Map());
      const known = locations.get(id), key = program.cstring(name);
      if (!known.has(key)) known.set(key, add(gl.getUniformLocation(things[id], key)) || -1);
      return known.get(key);
    },

    glBufferData: (target, size, p, usage) => (p === 0n ? gl.bufferData(target, n(size), usage) : gl.bufferData(target, program.bytes(p, size), usage)),
    glBufferSubData: (target, at, size, p) => gl.bufferSubData(target, n(at), program.bytes(p, size)),
    glVertexAttribPointer: (i, size, type, share, stride, at) => gl.vertexAttribPointer(i, size, type, !!share, stride, n(at)),
    glVertexAttribIPointer: (i, size, type, stride, at) => gl.vertexAttribIPointer(i, size, type, stride, n(at)),
    glDrawElements: (mode, count, type, at) => gl.drawElements(mode, count, type, n(at)),
    glDrawElementsInstanced: (mode, count, type, at, instances) => gl.drawElementsInstanced(mode, count, type, n(at), instances),

    glTexImage2D: (target, level, inner, w, h, border, format, type, p) => gl.texImage2D(target, level, inner, w, h, border, format, type, pixels(type, p)),
    glTexImage3D: (target, level, inner, w, h, d, border, format, type, p) => gl.texImage3D(target, level, inner, w, h, d, border, format, type, pixels(type, p)),
    glTexSubImage2D: (target, level, x, y, w, h, format, type, p) => gl.texSubImage2D(target, level, x, y, w, h, format, type, pixels(type, p)),
    glTexSubImage3D: (target, level, x, y, z, w, h, d, format, type, p) => gl.texSubImage3D(target, level, x, y, z, w, h, d, format, type, pixels(type, p)),
    glReadPixels: (x, y, w, h, format, type, p) => gl.readPixels(x, y, w, h, format, type, pixels(type, p)),
  });
}

/**
 * Options for `load` that let a program draw on `canvas`. Pass it on whole, or
 * spread it among others. An HTML canvas gets the size it has on the page, and
 * is listened to; for an OffscreenCanvas call `resize`, `pointer` and `key`.
 */
export function webgl(canvas, { context = {} } = {}) {
  const gl = canvas.getContext('webgl2', { alpha: false, ...context });
  if (!gl) throw new Error('this browser or device has no WebGL 2');
  const shown = typeof HTMLCanvasElement !== 'undefined' && canvas instanceof HTMLCanvasElement;
  const pointer = { x: 0, y: 0, buttons: 0 }, keys = new Set();
  let stopped = false, waiting, size;

  const screen = {
    gl,
    imports: (program) => ({
      ...glImports(gl, program),
      webgl_key: (name, length) => Number(keys.has(program.text(name, length))),
    }),
    waits: {
      'webgl.frame': (at, program) => new Promise((resolve) => {
        const end = () => { waiting = undefined; resolve(0n); };
        if (stopped) { end(); return; }
        waiting = end;
        requestAnimationFrame((now) => {
          if (stopped) return;
          if (shown) {
            const box = canvas.getBoundingClientRect(), scale = globalThis.devicePixelRatio || 1;
            size = [Math.round(box.width * scale), Math.round(box.height * scale)];
          }
          if (size && size[0] > 0 && size[1] > 0 && (canvas.width !== size[0] || canvas.height !== size[1])) [canvas.width, canvas.height] = size;
          const { width, height } = canvas;
          new Float64Array(program.memory.buffer, Number(at), 6).set([now / 1000, width, height, pointer.x * width, (1 - pointer.y) * height, pointer.buttons]);
          waiting = undefined;
          resolve(1n);
        });
      }),
    },
    /** Where the pointer is, as shares of the canvas from its top left corner. */
    pointer(x, y, buttons) { Object.assign(pointer, { x, y, buttons }); },
    /** `name` as in `KeyboardEvent.code`. */
    key(name, down) { if (down) keys.add(name); else keys.delete(name); },
    resize(width, height) { size = [width, height]; },
    /** Let the program's loop over its frames end. */
    stop() { stopped = true; waiting?.(); },
  };
  if (shown) listen(canvas, screen);
  return screen;
}

/** Pass on the pointer and keys of an element. `to` has the methods `pointer` and `key` of a screen. */
export function listen(element, to) {
  const move = (e) => {
    const box = element.getBoundingClientRect();
    to.pointer((e.clientX - box.left) / box.width, (e.clientY - box.top) / box.height, e.buttons);
  };
  const held = new Set();
  if (element.tabIndex < 0) element.tabIndex = 0;
  element.addEventListener('pointerdown', (e) => { element.setPointerCapture(e.pointerId); move(e); });
  for (const kind of ['pointermove', 'pointerup', 'pointercancel']) element.addEventListener(kind, move);
  element.addEventListener('keydown', (e) => {
    if (e.ctrlKey || e.metaKey || e.altKey || e.code === 'Tab') return;
    if (/^(Arrow|Space|Page|Home|End)/.test(e.code)) e.preventDefault(); // these scroll the page
    held.add(e.code); to.key(e.code, true);
  });
  element.addEventListener('keyup', (e) => { held.delete(e.code); to.key(e.code, false); });
  element.addEventListener('blur', () => { for (const code of held) to.key(code, false); held.clear(); });
}
