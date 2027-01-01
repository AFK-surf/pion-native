// What everything that draws on the graphics card shares.

/** Marks what went wrong there: FFmpeg can do it in its place. */
export const cardError = (message) => Object.assign(new Error(`draw: ${message}`), { outside: 'draw' });

// A picture made smaller or larger as swscale does it, which looks at all the pixels that go into one and weighs them: by a
// tent (`bilinear`), by the curve of `bicubic` with 0 and 0.6, by that with 1 and 0, a B-spline, by how much of each lies in there
// (`area`), or by the one that `cubicOf` gives.
export const SCALED = `
const int TENT = 0, BICUBIC = 1, SPLINE = 2, AREA = 3, CUBIC = 4;
uniform vec2 cubic; // the two numbers of the last

// How far \`x\` is from the middle, in pixels of the result, of which one of the picture measures \`each\`.
float weight(int kind, float x, float each) {
  x = abs(x);
  if (kind == TENT) return max(0.0, 1.0 - x);
  if (kind == AREA) return clamp((min(x + 0.5 * each, 0.5) - max(x - 0.5 * each, -0.5)) / each, 0.0, 1.0);
  if (kind == SPLINE) return x < 1.0 ? (4.0 + x * x * (3.0 * x - 6.0)) / 6.0 : x < 2.0 ? (2.0 - x) * (2.0 - x) * (2.0 - x) / 6.0 : 0.0;
  if (kind == CUBIC) {
    float b = cubic.x, c = cubic.y;
    if (x < 1.0) return (6.0 - 2.0 * b + x * x * (12.0 * b + 6.0 * c - 18.0 + x * (12.0 - 9.0 * b - 6.0 * c))) / 6.0;
    return x < 2.0 ? (8.0 * b + 24.0 * c + x * (-12.0 * b - 48.0 * c + x * (6.0 * b + 30.0 * c - x * (b + 6.0 * c)))) / 6.0 : 0.0;
  }
  if (x < 1.0) return 1.0 + x * x * (1.4 * x - 2.4);
  return x < 2.0 ? 2.4 + x * (-4.8 + x * (3.0 - 0.6 * x)) : 0.0;
}

// What is at \`where\`, 0..1, of which \`pixels\` go into one, at least 1. Beyond \`piece\` it is as at its edge.
vec3 scaled(sampler2D from, vec2 where, vec2 pixels, int kind, vec4 piece) {
  ivec2 size = textureSize(from, 0);
  ivec2 least = ivec2(round(piece.xy * vec2(size)));
  ivec2 most = ivec2(round(piece.zw * vec2(size))) - 1;
  vec2 centre = where * vec2(size) - 0.5;
  if (kind == BICUBIC && pixels.x <= 1.0001 && pixels.y <= 1.0001) {
    vec2 near = round(centre);
    if (all(lessThan(abs(centre - near), vec2(1e-4)))) return texelFetch(from, clamp(ivec2(near), least, most), 0).rgb;
  }
  vec2 reach = kind == AREA ? 0.5 * pixels + 0.5 : pixels * (kind == TENT ? 1.0 : 2.0);
  ivec2 first = ivec2(floor(centre - reach)) + 1;
  ivec2 last = ivec2(ceil(centre + reach)) - 1;
  vec3 sum = vec3(0);
  float all = 0.0;
  for (int y = first.y; y <= last.y; y++) {
    float down = weight(kind, (float(y) - centre.y) / pixels.y, 1.0 / pixels.y);
    if (down == 0.0) continue;
    vec3 row = vec3(0);
    float along = 0.0;
    for (int x = first.x; x <= last.x; x++) {
      float w = weight(kind, (float(x) - centre.x) / pixels.x, 1.0 / pixels.x);
      row += w * texelFetch(from, clamp(ivec2(x, y), least, most), 0).rgb;
      along += w;
    }
    sum += down * row;
    all += down * along;
  }
  return clamp(sum / all, 0.0, 1.0);
}`;
export const [TENT, BICUBIC, SPLINE, AREA, CUBIC] = [0, 1, 2, 3, 4]; // as in there
