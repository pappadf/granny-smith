// How the screen canvas is scaled to the page (#470 A).
//
// The canvas keeps the framebuffer's resolution and CSS scales it by the
// zoom.  Nearest-neighbour scaling (image-rendering: pixelated) is exact only
// when every source pixel becomes the same whole number of device pixels.
// At any other scale (150 %, or 100 % on a 1.25x display) it maps source
// pixels to alternating 1- and 2-pixel runs, and a fine pattern such as the
// Finder's one-dot desktop checkerboard turns into broad light and dark
// bands, the beat between the two grids.  There the browser's smooth
// scaling is the faithful picture: the checkerboard becomes an even grey.

// True when `cssPx` CSS pixels of the canvas cover a whole number (at least
// 1) of device pixels per source pixel of `srcPx`.
export function wholeScale(cssPx: number, srcPx: number, dpr: number): boolean {
  if (srcPx <= 0 || cssPx <= 0 || dpr <= 0) return false;
  const s = (cssPx * dpr) / srcPx;
  return s >= 1 - 1e-6 && Math.abs(s - Math.round(s)) < 1e-6;
}

// The image-rendering for a canvas of `srcW` x `srcH` drawn `cssW` x `cssH`
// CSS pixels at device pixel ratio `dpr`: sharp at a whole scale on both
// axes, smooth otherwise.
export function screenRendering(
  cssW: number,
  cssH: number,
  srcW: number,
  srcH: number,
  dpr: number,
): 'pixelated' | 'auto' {
  return wholeScale(cssW, srcW, dpr) && wholeScale(cssH, srcH, dpr) ? 'pixelated' : 'auto';
}
