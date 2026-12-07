import js from '@eslint/js';
import tseslint from 'typescript-eslint';
import svelte from 'eslint-plugin-svelte';
import svelteParser from 'svelte-eslint-parser';
import globals from 'globals';

export default [
  { ignores: ['dist/**', 'dist-demo/**', 'node_modules/**', '.svelte-kit/**'] },
  js.configs.recommended,
  ...tseslint.configs.recommended,
  ...svelte.configs['flat/recommended'],
  {
    languageOptions: {
      globals: {
        ...globals.browser,
        ...globals.es2022,
      },
    },
  },
  {
    files: ['**/*.svelte'],
    languageOptions: {
      parser: svelteParser,
      parserOptions: {
        parser: tseslint.parser,
        extraFileExtensions: ['.svelte'],
        svelteFeatures: { runes: true },
      },
    },
  },
  {
    files: ['*.config.ts', '*.config.js'],
    languageOptions: { globals: { ...globals.node } },
  },
  {
    // The package stands alone: it knows nothing of the web UI and never
    // imports from it, so that it can be published and used on its own.
    files: ['**/*.{ts,js,svelte}'],
    rules: {
      'no-restricted-imports': [
        'error',
        {
          patterns: [
            {
              group: ['**/web2/**', '../web2*', '**/web2'],
              message: '@granny-smith/pivot is standalone: it never imports from app/web2.',
            },
            {
              group: ['../draw/**', '../../draw/**'],
              message: "Import the drawing package as '@granny-smith/draw'.",
            },
          ],
        },
      ],
    },
  },
];
