// The TypeScript preprocessor, when this package's own dependencies are
// installed.  An app that compiles these sources itself (web2 imports them
// as source) may not install them; Svelte 5 strips the type annotations the
// components use without it.
let preprocess = [];
try {
  const { vitePreprocess } = await import('@sveltejs/vite-plugin-svelte');
  preprocess = [vitePreprocess()];
} catch {
  // Not installed here: the compiler's own TypeScript support suffices
}

export default { preprocess, compilerOptions: { runes: true } };
