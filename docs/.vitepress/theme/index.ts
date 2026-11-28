// chirp docs theme — default theme plus brand colors (see custom.css in the same directory)
// VitePress discovers this file automatically; no reference needed in config.mts.
import { h } from 'vue';
import DefaultTheme from 'vitepress/theme';
import HomeCarousel from './HomeCarousel.vue';
import './custom.css';

// Homepage UI carousel (user directive): below the hero, above the features. The home-features-before slot
// only applies on layout: home pages (docs/index.md is the only home page here); other pages are unaffected.
export default {
  ...DefaultTheme,
  Layout: () =>
    h(DefaultTheme.Layout, null, {
      'home-features-before': () => h(HomeCarousel),
    }),
};
