import { load } from './bhop.mjs';
import { paint } from './highlight.mjs';

const canvas = document.getElementById('view'), { width, height } = canvas;
const context = canvas.getContext('2d');

const program = await load(fetch('mandelbrot.wasm'));
const { render, malloc } = program.exports;
const pixels = malloc(BigInt(width * height * 4)); // pointers are BigInts

let x = -0.6, y = 0, scale = 0.0042;
function draw() {
  const start = performance.now();
  render(pixels, width, height, x, y, scale, 600);
  const ms = Math.round(performance.now() - start);
  const image = new ImageData(new Uint8ClampedArray(program.bytes(pixels, width * height * 4)), width, height);
  context.putImageData(image, 0, 0);
  document.getElementById('time').textContent = `${width} by ${height} pixels in ${ms} ms`;
}
draw();

canvas.addEventListener('click', (e) => {
  const box = canvas.getBoundingClientRect();
  x += ((e.clientX - box.left) / box.width - 0.5) * width * scale;
  y += ((e.clientY - box.top) / box.height - 0.5) * height * scale;
  scale *= e.shiftKey ? 2 : 0.5;
  draw();
});

// Show the sources of this page.
document.getElementById('script').textContent = (await (await fetch('demo.mjs')).text()).split('\ncanvas.add')[0];
document.getElementById('program').innerHTML = paint(await (await fetch('mandelbrot.bhop')).text());
