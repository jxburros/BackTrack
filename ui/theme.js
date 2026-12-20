// Before first paint (index.html loads this in <head>, before the styles): the server sets the
// app's theme; light mode (bt-theme) or ?theme= overrides it. A file, not an inline script, so
// the page's Content-Security-Policy needs no 'unsafe-inline' for scripts.
(() => {
  const html = document.documentElement;
  html.dataset.appTheme = html.dataset.theme;
  let pick = '';
  try { pick = localStorage.getItem('bt-theme') || ''; } catch {}
  const q = new URLSearchParams(location.search).get('theme');
  if (q) pick = q;
  if (['xerox-riot', 'blast-zone', 'wiretap'].includes(pick)) html.dataset.theme = pick;
})();
