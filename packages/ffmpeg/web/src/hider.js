// The covers of a picture (`cover.js`) by the graphics card, on a copy of it, so that the picture stays as it is for others. The
// same is done in FFmpeg's place by the bridge (`pion_ffmpeg_web_hide.h`), to the numbers of the file.

import { BEFORE_SMALL, paintFor } from './edit.js';
import { AREA, cardError, SCALED, SPLINE } from './shaders.js';

// What a shader has to look up of the blocks, a row for each: in which one a column and a row of the cover are, and where they
// meet, from the left of the picture and from the top of the cover.
const [ACROSS, DOWN, EDGES_ACROSS, EDGES_DOWN] = [0, 1, 2, 3];

// One pixel for each block, which is the mean of all of it: first of each of its rows, then of those.
const MEAN = `#version 300 es
precision highp float;
precision highp int;
precision highp usampler2D;
out vec4 result;
uniform sampler2D picture;
uniform usampler2D lists;
uniform bool isDown;
uniform int top; // the row to begin with

void main() {
  ivec2 at = ivec2(gl_FragCoord.xy);
  ivec2 one = isDown ? ivec2(at.y, ${EDGES_DOWN}) : ivec2(at.x, ${EDGES_ACROSS});
  int from = int(texelFetch(lists, one, 0).r), until = int(texelFetch(lists, one + ivec2(1, 0), 0).r);
  vec3 sum = vec3(0);
  for (int i = from; i < until; i++) sum += texelFetch(picture, isDown ? ivec2(at.x, i) : ivec2(i, top + at.y), 0).rgb;
  result = vec4(sum / float(until - from), 1);
}`;

// Paints the cover over its place in the picture, which is as large as the frame it is drawn into, its first row the first one in memory.
const [BLOCKS, BLUR, PLAIN] = [0, 1, 2];
const COVER = `#version 300 es
precision highp float;
precision highp int;
precision highp usampler2D;
out vec4 result;
uniform sampler2D small; // a pixel for each block, or the picture so small that it is out of focus when it is large again
uniform usampler2D lists;
uniform int look;
uniform ivec2 corner; // the left and the top of its place
uniform vec2 whole; // the size of the picture
uniform vec3 colour;
uniform bool isRound;
uniform vec2 middle, radii;
${SCALED}

void main() {
  vec2 at = gl_FragCoord.xy;
  vec3 rgb = colour;
  if (look == ${BLOCKS}) {
    ivec2 own = ivec2(at) - corner;
    rgb = texelFetch(small, ivec2(texelFetch(lists, ivec2(own.x, ${ACROSS}), 0).r, texelFetch(lists, ivec2(own.y, ${DOWN}), 0).r), 0).rgb;
  } else if (look == ${BLUR}) {
    rgb = scaled(small, at / whole, vec2(1), SPLINE, vec4(0, 0, 1, 1));
  }
  float much = 1.0;
  if (isRound) {
    // Nothing is left within, and beyond it there is less and less of the cover for one pixel.
    vec2 share = (at - middle) / radii;
    float far = length(share);
    if (far > 1.0) much = max(0.0, 1.0 - (far - 1.0) * far / length(share / radii));
  }
  result = vec4(rgb, much);
}`;

/** What all of them on one card draw with. */
class Tools {
  constructor(card) {
    const { gl } = card;
    this.mean = card.link(MEAN);
    this.meanAt = card.places(this.mean, ['lists', 'isDown', 'top']);
    this.cover = card.link(COVER);
    this.coverAt = card.places(this.cover, ['lists', 'look', 'corner', 'whole', 'colour', 'isRound', 'middle', 'radii']);
    [this.from, this.to] = [gl.createFramebuffer(), gl.createFramebuffer()];
    for (const [program, at] of [[this.mean, this.meanAt], [this.cover, this.coverAt]]) {
      gl.useProgram(program);
      gl.uniform1i(at.lists, 4);
    }
  }
}

export class Hider {
  key = null; // what lies on the picture in `whole`
  whole = { texture: null }; // the picture with its covers
  works = []; // for each of them the textures that it is made with
  isNew = false; // some of them have another size than before, so that there may be no room for them

  constructor(card) {
    this.card = card;
  }

  /** The picture is another one. */
  forget() {
    this.key = null;
  }

  /** The texture with the picture that is in `texture` and `covers` on it, one after the other. */
  cover(texture, picture, covers) {
    const key = JSON.stringify(covers);
    if (this.key === key) return this.whole.texture;
    this.key = null; // until all of it is there
    const { card, whole } = this;
    const { gl } = card;
    const { width, height, stream } = picture;
    const tools = (card.tools ??= new Tools(card));
    gl.activeTexture(gl.TEXTURE0);
    this.makeRoom(whole, width, height);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, tools.from);
    gl.framebufferTexture2D(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, tools.to);
    gl.framebufferTexture2D(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, whole.texture, 0);
    gl.blitFramebuffer(0, 0, width, height, 0, 0, width, height, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    for (const [i, cover] of covers.entries()) this.lay(tools, paintFor(stream, cover, picture), (this.works[i] ??= { steps: [], lists: null }));
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.useProgram(card.program);
    // Asking waits for the card, so only where something may have gone wrong: a cover that is not there would show all.
    const error = this.isNew ? gl.getError() : gl.NO_ERROR;
    card.check();
    if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
    this.isNew = false;
    this.key = key;
    return whole.texture;
  }

  /** One of them, on what is there by now. */
  lay(tools, { look, left, top, right, bottom, xs, ys, columns, rows, colour, round }, work) {
    const { card, whole } = this;
    const { gl } = card;
    const [width, height] = [right - left, bottom - top];
    let small = null;
    if (look === 'blur') {
      const steps = [
        this.step(work, 0, Math.min(whole.width, columns * BEFORE_SMALL), Math.min(whole.height, rows * BEFORE_SMALL)),
        this.step(work, 1, columns, rows),
      ];
      card.shrink(whole.texture, [{ ...steps[0], kind: AREA }, { ...steps[1], kind: SPLINE }]);
      small = steps[1].texture;
    } else if (look === 'blocks') {
      this.list(work, { left, top, width, height, xs, ys });
      const steps = [this.step(work, 0, xs.length - 1, height), this.step(work, 1, xs.length - 1, ys.length - 1)];
      gl.useProgram(tools.mean);
      gl.bindFramebuffer(gl.FRAMEBUFFER, tools.to);
      for (const [i, step] of steps.entries()) {
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, i === 0 ? whole.texture : steps[0].texture);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, step.texture, 0);
        gl.viewport(0, 0, step.width, step.height);
        gl.uniform1i(tools.meanAt.isDown, i);
        gl.uniform1i(tools.meanAt.top, i === 0 ? top : 0);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
      }
      small = steps[1].texture;
    }
    const at = tools.coverAt;
    gl.useProgram(tools.cover);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, small);
    gl.bindFramebuffer(gl.FRAMEBUFFER, tools.to);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, whole.texture, 0);
    gl.viewport(left, top, width, height);
    gl.uniform1i(at.look, look === 'blocks' ? BLOCKS : look === 'blur' ? BLUR : PLAIN);
    gl.uniform2i(at.corner, left, top);
    gl.uniform2f(at.whole, whole.width, whole.height);
    gl.uniform3f(at.colour, ...colour.map((value) => value / 255));
    gl.uniform1i(at.isRound, round !== null);
    if (round !== null) {
      gl.uniform2f(at.middle, round.x, round.y);
      gl.uniform2f(at.radii, round.a, round.b);
      gl.enable(gl.BLEND);
      gl.blendFuncSeparate(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
    }
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.disable(gl.BLEND);
  }

  step(work, i, width, height) {
    return this.makeRoom((work.steps[i] ??= { texture: null }), width, height);
  }

  /** Has `one` a texture of that size, in the active unit. */
  makeRoom(one, width, height) {
    const { gl, largest } = this.card;
    if (one.width === width && one.height === height) return one;
    if (Math.max(width, height) > largest) throw cardError('too large for the card');
    if (one.texture === null) one.texture = this.card.texture();
    else gl.bindTexture(gl.TEXTURE_2D, one.texture);
    one.width = 0;
    this.isNew = true;
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, width, height, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    return Object.assign(one, { width, height });
  }

  /** Has what is to be looked up of the blocks in the unit of its own, where only such a texture may be. */
  list(work, { left, top, width, height, xs, ys }) {
    const { gl } = this.card;
    gl.activeTexture(gl.TEXTURE4);
    if (work.lists === null) work.lists = this.card.texture();
    else gl.bindTexture(gl.TEXTURE_2D, work.lists);
    const key = `${left} ${top} ${width} ${height} ${xs} ${ys}`;
    if (work.listed !== key) this.fill(work, key, { left, top, width, height, xs, ys });
    gl.activeTexture(gl.TEXTURE0);
  }

  fill(work, key, { left, top, width, height, xs, ys }) {
    const { gl } = this.card;
    const side = Math.max(width, height, xs.length, ys.length);
    const all = new Uint16Array(side * 4);
    for (const [row, edges, from] of [[ACROSS, xs, left], [DOWN, ys, top]]) {
      for (let i = 0; i < edges.length - 1; i++) all.fill(i, row * side + edges[i] - from, row * side + edges[i + 1] - from);
    }
    all.set(xs, EDGES_ACROSS * side);
    all.set(ys.map((y) => y - top), EDGES_DOWN * side);
    this.isNew = true;
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.R16UI, side, 4, 0, gl.RED_INTEGER, gl.UNSIGNED_SHORT, all);
    work.listed = key;
  }

  close() {
    const { gl } = this.card;
    for (const { texture } of [this.whole, ...this.works.flatMap(({ steps, lists }) => [...steps, { texture: lists }])]) gl.deleteTexture(texture);
    Object.assign(this, { key: null, whole: { texture: null }, works: [] });
  }
}
