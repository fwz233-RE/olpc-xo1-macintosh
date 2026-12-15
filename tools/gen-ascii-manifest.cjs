const fs = require('fs');
const path = require('path');

(async () => {
  const dir = process.argv[2];
  const outPath = process.argv[3];
  const pdir = path.join(dir, 'pieces');
  const files = fs.readdirSync(pdir).filter(f => f.endsWith('.js')).sort();

  // Probe exact runtime value of `t % EXPR`, `makeSim(rate, roundSteps)`, or named PERIOD/LOOP/CYCLE
  async function probeRuntimeCycle(fullPath, src) {
    const probes = [];
    // 1. makeSim(rate, roundSteps, ...)
    const simM = src.match(/makeSim\s*\(\s*([^,]+)\s*,\s*([^,]+)\s*,/);
    if (simM) probes.push(`(() => { const _r = (${simM[1]}), _s = (${simM[2]}); return (_r > 0 && _s > 0) ? _s / _r : 0; })()`);

    // 2. Direct `t % (expr)` or `t % IDENT` inside the render function
    const modRe = /\bt\s*%\s*(\([^;\n{}]+\)|[A-Za-z_][A-Za-z0-9_]*|[0-9]+(?:\.[0-9]+)?)/g;
    let cm;
    const seen = new Set();
    while ((cm = modRe.exec(src))) {
      let expr = cm[1].trim();
      // Balance parens if over-matched
      if (expr.startsWith('(')) {
        let d = 0, end = -1;
        for (let i = 0; i < expr.length; i++) {
          if (expr[i] === '(') d++;
          else if (expr[i] === ')') { d--; if (d === 0) { end = i; break; } }
        }
        if (end > 0) expr = expr.slice(0, end + 1);
      }
      if (!seen.has(expr)) { seen.add(expr); probes.push(`(Number(${expr}) || 0)`); }
    }

    if (!probes.length) return 0;

    // Inject probe inside the `return (t) => {` body (works for both top-level and closure vars!)
    const fnRe = /return\s*\(\s*t(?:\s*=\s*[^)]+)?\s*\)\s*=>\s*\{/;
    if (!fnRe.test(src)) return 0;

    globalThis.__AM_CYC = 0;
    const probeCode = `if (!globalThis.__AM_CYC) { try { const _vals = [${probes.join(',')}].filter(v => isFinite(v) && v >= 1.5 && v <= 180); if (_vals.length) globalThis.__AM_CYC = Math.max(..._vals); } catch(_){} }`;
    const patched = src.replace(fnRe, m => m + ' ' + probeCode + ' ');
    const tmpFile = path.join(pdir, '.__probe_tmp.mjs');
    try {
      fs.writeFileSync(tmpFile, patched, 'utf8');
      const mod = await import('file:///' + tmpFile.replace(/\\/g, '/') + '?q=' + Math.random());
      const draw = mod.default();
      draw(0.1);
      const v = globalThis.__AM_CYC || 0;
      return v;
    } catch (_) {
      return 0;
    } finally {
      try { fs.unlinkSync(tmpFile); } catch (_) {}
    }
  }

  function staticFallback(src, meta) {
    if (meta.loop && meta.loop > 0) return { sec: Number(meta.loop), exact: true, src: 'meta.loop' };
    const consts = {};
    let cm;
    const cRe = /\b([A-Za-z_][A-Za-z0-9_]*)\s*=\s*([0-9]+(?:\.[0-9]+)?)(?=\s*[,;\)])/g;
    while ((cm = cRe.exec(src))) { if (!(cm[1] in consts)) consts[cm[1]] = parseFloat(cm[2]); }
    for (const k of ['PERIOD', 'CYCLE', 'LOOP', 'DURATION', 'CYCLE_S', 'LOOP_S', 'SPAN', 'P']) {
      if (consts[k] && consts[k] >= 1.5 && consts[k] <= 120) {
        const re = new RegExp('\\bt\\b[^\\n;]{0,36}\\b' + k + '\\b|\\b' + k + '\\b[^\\n;]{0,36}\\bt\\b');
        if (re.test(src)) return { sec: consts[k], exact: true, src: 'const:' + k };
      }
    }
    const crosses = [];
    const crossRe = /\(\s*t\s*\*\s*([0-9]+(?:\.[0-9]+)?|[A-Za-z_][A-Za-z0-9_]*)[^)]*\)\s*%\s*\(?([0-9]+(?:\.[0-9]+)?|[A-Za-z_][A-Za-z0-9_]*)/g;
    while ((cm = crossRe.exec(src))) {
      const sp = isNaN(cm[1]) ? consts[cm[1]] : parseFloat(cm[1]);
      const dist = isNaN(cm[2]) ? consts[cm[2]] : parseFloat(cm[2]);
      if (sp > 0 && dist > 0) { const s = dist / sp; if (s >= 3 && s <= 60) crosses.push(s); }
    }
    if (crosses.length) return { sec: Math.max(...crosses), exact: false, src: 'cross' };

    const divs = [];
    const divRe = /\bt\s*\/\s*([0-9]+(?:\.[0-9]+)?|[A-Za-z_][A-Za-z0-9_]*)/g;
    while ((cm = divRe.exec(src))) {
      const v = isNaN(cm[1]) ? consts[cm[1]] : parseFloat(cm[1]);
      if (v && v >= 2 && v <= 60) divs.push(v);
    }
    if (divs.length) return { sec: Math.max(...divs), exact: false, src: 't/div' };

    const trigs = [];
    const trigRe = /(?:sin|cos)\(\s*t\s*\*\s*([0-9]+(?:\.[0-9]+)?)/g;
    while ((cm = trigRe.exec(src))) {
      const w = parseFloat(cm[1]);
      if (w >= 0.15 && w <= 12) trigs.push((2 * Math.PI) / w);
    }
    if (trigs.length) return { sec: Math.min(30, Math.max(8, Math.max(...trigs))), exact: false, src: 'trig' };
    return { sec: 15, exact: false, src: 'ambient' };
  }

  const rows = [];
  const stats = {};
  for (const f of files) {
    const full = path.join(pdir, f);
    const src = fs.readFileSync(full, 'utf8');
    const mod = await import('file:///' + full.replace(/\\/g, '/'));
    const m = mod.meta;
    let cyc = null;
    if (m.loop && m.loop > 0) {
      cyc = { sec: Number(m.loop), exact: true, src: 'meta.loop' };
    } else {
      const probed = await probeRuntimeCycle(full, src);
      if (probed >= 1.5) cyc = { sec: probed, exact: true, src: 'runtime-probe' };
      else cyc = staticFallback(src, m);
    }

    if (!cyc.exact) {
      try {
        const draw = mod.default();
        const f0 = draw(0.0);
        const s0 = typeof f0 === 'string' ? f0 : (f0.text + '|' + (f0.color || ''));
        let found = 0;
        for (let t = 2; t <= 40; t += 0.5) {
          const ft = draw(t);
          const st = typeof ft === 'string' ? ft : (ft.text + '|' + (ft.color || ''));
          if (st === s0) {
            const f1 = draw(0.5), f2 = draw(t + 0.5);
            const s1 = typeof f1 === 'string' ? f1 : (f1.text + '|' + (f1.color || ''));
            const s2 = typeof f2 === 'string' ? f2 : (f2.text + '|' + (f2.color || ''));
            if (s1 === s2 && s1 !== s0) { found = t; break; }
          }
        }
        if (found > 0) cyc = { sec: found, exact: true, src: 'dynamic' };
      } catch (_) {}
    }

    let playSec = cyc.sec;
    if (playSec < 7.0) {
      playSec = playSec * Math.ceil(7.0 / playSec);
    }
    if (playSec > 75.0) playSec = 75.0;
    playSec = Math.round(playSec * 100) / 100;

    stats[cyc.src] = (stats[cyc.src] || 0) + 1;
    const cleanName = String(m.name || m.slug).replace(/[\t\r\n]/g, ' ');
    const cleanCat = String(m.category || '').replace(/[\t\r\n]/g, ' ');
    const cell = m.cell === 'square' ? 'square' : 'text';
    const look = String(m.look || 'original');
    rows.push([m.slug, cleanName, cleanCat, m.cols, m.rows, m.fps, cell, look, playSec.toFixed(2), cyc.src].join('\t'));
  }

  fs.writeFileSync(outPath, rows.join('\n') + '\n', 'utf8');
  console.log('WROTE', rows.length, 'pieces');
  console.log('SOURCES:', stats);
  // Show our 4 test pieces!
  for (const slug of ['alien-wave', 'api-request-inspector', 'binary-search-steps', 'bar-chart-race', 'bios-setup', 'basic-loop-prompt']) {
    const r = rows.find(x => x.startsWith(slug + '\t'));
    console.log('CHECK:', r);
  }
})();
