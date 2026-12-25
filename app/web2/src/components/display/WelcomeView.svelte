<script lang="ts">
  import { layout } from '@/state/layout.svelte';
  import WelcomeHomeSlide from './WelcomeHomeSlide.svelte';
  import WelcomeConfigSlide from './WelcomeConfigSlide.svelte';

  let homeEl: HTMLDivElement | undefined = $state();
  let configEl: HTMLDivElement | undefined = $state();

  // What Tab can reach, first in document order.
  const TABBABLE =
    'button:not([disabled]), [href], input:not([disabled]), select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';

  // On a change of slide, focus goes into the one shown when it was in the
  // one hidden (or nowhere): it stayed on the hidden slide's button, and Tab
  // walked its invisible controls (E1-15).  The hidden slide is inert.
  let shown = layout.welcomeSlide;
  $effect(() => {
    const slide = layout.welcomeSlide;
    if (slide === shown) return;
    shown = slide;
    const active = slide === 'home' ? homeEl : configEl;
    const hidden = slide === 'home' ? configEl : homeEl;
    const at = document.activeElement;
    if (!active || (at && at !== document.body && !hidden?.contains(at))) return;
    active.querySelector<HTMLElement>(TABBABLE)?.focus();
  });
</script>

<div class="welcome-view">
  <div class="welcome-slides">
    <div
      class="welcome-slide"
      class:active={layout.welcomeSlide === 'home'}
      inert={layout.welcomeSlide !== 'home'}
      bind:this={homeEl}
    >
      <WelcomeHomeSlide />
    </div>
    <div
      class="welcome-slide"
      class:active={layout.welcomeSlide === 'configuration'}
      inert={layout.welcomeSlide !== 'configuration'}
      bind:this={configEl}
    >
      <WelcomeConfigSlide />
    </div>
  </div>
</div>

<style>
  .welcome-view {
    position: absolute;
    inset: 0;
    display: flex;
    align-items: stretch;
    justify-content: center;
    overflow: hidden;
    color: var(--gs-text);
    font-size: var(--gs-font-size-base);
    line-height: 16px;
  }
  .welcome-slides {
    width: 100%;
    height: 100%;
    position: relative;
  }
  /* Slide stack: 250 ms ease-out opacity + 10 px translateX. */
  .welcome-slide {
    position: absolute;
    inset: 0;
    display: flex;
    align-items: flex-start;
    justify-content: center;
    overflow: auto;
    opacity: 0;
    transform: translateX(10px);
    pointer-events: none;
    transition:
      opacity var(--gs-duration-slow) var(--gs-ease-out),
      transform var(--gs-duration-slow) var(--gs-ease-out);
  }
  .welcome-slide.active {
    opacity: 1;
    transform: none;
    pointer-events: auto;
  }
</style>
