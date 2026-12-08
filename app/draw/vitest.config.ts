import { defineConfig } from 'vitest/config';

// The package is framework-free and DOM-free at its core: tests run in node.
export default defineConfig({
  test: {
    environment: 'node',
    include: ['tests/**/*.test.ts'],
  },
});
