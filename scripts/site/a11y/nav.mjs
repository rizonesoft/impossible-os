// Measures the navigation of one page in Chromium at several widths, for
// scripts/site/tests/test_build.py to assert on:
//   node scripts/site/a11y/nav.mjs <page.html> <links selector> <width>...
// stdout: one {"width", "over": how far the page is wider than the window,
//          "bar": the height of the bar, "lines": rows the shown links stand in, "links": [text of the links shown], "menu": whether a
//          menu button shows, "opened": the links shown once it is pressed, "expanded": what it then says of
//          itself, "outside": how many of those leave the window, "closed": the links shown after Escape} a width
import { pathToFileURL } from 'node:url';
import { chromium } from 'playwright-core';

const [file, selector, ...widths] = process.argv.slice(2);
if (!file || !selector || !widths.length) { console.error('usage: nav.mjs <page.html> <selector> <width>...'); process.exit(2); }
const browser = await chromium.launch({ executablePath: process.env.CHROME || undefined });
try {
  const ctx = await browser.newContext();
  await ctx.route('**/*', (r) => (r.request().url().startsWith('file:') ? r.continue() : r.abort()));
  const page = await ctx.newPage();
  const shown = () => page.evaluate((sel) => {
    const seen = [...document.querySelectorAll(sel)].filter((a) => a.getClientRects().length);
    const boxes = seen.map((a) => a.getBoundingClientRect());
    return { links: seen.map((a) => a.textContent.trim()),
             lines: new Set(boxes.map((b) => Math.round((b.top + b.bottom) / 2))).size,
             outside: boxes.filter((b) => b.left < 0 || b.right > innerWidth || b.top < 0 || b.bottom > innerHeight).length,
             bar: Math.round((document.querySelector('nav, header')).getBoundingClientRect().height),
             over: document.documentElement.scrollWidth - document.documentElement.clientWidth };
  }, selector);
  const out = [];
  for (const width of widths.map(Number)) {
    await page.setViewportSize({ width, height: 700 });
    await page.goto(pathToFileURL(file).href, { waitUntil: 'load' });
    const at = await shown();
    const button = page.locator('.nav-toggle');
    const menu = await button.count() > 0 && await button.isVisible();
    const row = { width, over: at.over, bar: at.bar, lines: at.lines, links: at.links, menu };
    if (menu) {
      await button.click();
      const open = await shown();
      Object.assign(row, { opened: open.links, outside: open.outside, expanded: await button.getAttribute('aria-expanded') });
      await page.keyboard.press('Escape');
      row.closed = (await shown()).links;
    }
    out.push(row);
  }
  process.stdout.write(JSON.stringify(out));
} finally {
  await browser.close();
}
