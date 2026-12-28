// Sound lab: try sounds on the train straight from the phone, with no code update.
// Nothing here is kept on the train. When a sound is right, read the numbers line
// to Claude and they get built into the train's code.
(function () {
  const START = {
    horn:    { name: 'Horn',          hz: 277,  hz2: 330, flip: 15, a: 180, gap: 80,  b: 550, repeat: false },
    forward: { name: 'Forward sound', hz: 120,  hz2: 0,   flip: 15, a: 45,  gap: 140, b: 35,  repeat: true },
    reverse: { name: 'Reverse sound', hz: 1000, hz2: 0,   flip: 15, a: 350, gap: 350, b: 0,   repeat: true }
  };
  // key, label, lowest, highest, step, unit
  const SLIDERS = [
    ['hz',   'Pitch',                          80, 2000, 1, 'Hz'],
    ['hz2',  'Second pitch (0 = off)',          0, 2000, 1, 'Hz'],
    ['flip', 'Flip speed between the pitches',  5,   60, 1, 'ms'],
    ['a',    'First sound length',             10, 1000, 5, 'ms'],
    ['gap',  'Gap',                             0, 1000, 5, 'ms'],
    ['b',    'Second sound length (0 = none)',  0, 1500, 5, 'ms']
  ];

  let which = 'horn';
  const sounds = JSON.parse(JSON.stringify(START));
  try {
    const kept = JSON.parse(localStorage.getItem('trainSoundLab') || 'null');
    if (kept) Object.keys(START).forEach(k => { if (kept[k]) Object.keys(START[k]).forEach(f => { if (f !== 'name' && typeof kept[k][f] === typeof START[k][f]) sounds[k][f] = kept[k][f]; }); });
  } catch (e) {}
  function keep() { try { localStorage.setItem('trainSoundLab', JSON.stringify(sounds)); } catch (e) {} }

  const style = document.createElement('style');
  style.textContent =
    '#lab input[type=range] { width:100%; height:44px; margin:0; accent-color:#2a64d8; }' +
    '#lab .labrow { display:flex; justify-content:space-between; align-items:baseline; gap:10px; color:var(--dim); font-size:.9rem; margin:10px 2px 0; }' +
    '#lab .labrow b { color:var(--ink); font-variant-numeric:tabular-nums; }' +
    '#lab .tabs button[aria-pressed=true] { background:var(--blue); }' +
    '#labNumbers { font-weight:600; overflow-wrap:anywhere; margin:12px 2px 0; }';
  document.head.appendChild(style);

  const box = $('lab');
  let html = '<div class="panel" style="margin-top:14px"><h2>Sound lab</h2>' +
    '<div class="row tabs">' + Object.keys(START).map(k => '<button class="small" type="button" data-tab="' + k + '">' + START[k].name + '</button>').join('') + '</div>';
  SLIDERS.forEach(s => {
    html += '<div class="labrow"><span id="labName_' + s[0] + '">' + s[1] + '</span><b><span id="labVal_' + s[0] + '"></span> ' + s[5] + '</b></div>' +
      '<input type="range" id="lab_' + s[0] + '" min="' + s[2] + '" max="' + s[3] + '" step="' + s[4] + '" aria-labelledby="labName_' + s[0] + '">';
  });
  html += '<div class="check"><input id="labRepeat" type="checkbox"><label for="labRepeat" style="margin:0">Keep repeating</label></div>' +
    '<div class="row"><button id="labPlay" class="primary" type="button">Play</button><button id="labStop" type="button">Stop</button></div>' +
    '<div class="row"><button id="labReset" class="small" type="button">Back to the starting numbers</button></div>' +
    '<p id="labNumbers"></p><p class="note" id="labMsg" role="status" aria-live="polite"></p>' +
    '<p class="hint">Letting go of a slider plays the sound. Tell Claude the numbers line when you like one.</p></div>';
  box.innerHTML = html;

  function show() {
    const s = sounds[which];
    SLIDERS.forEach(d => { $('lab_' + d[0]).value = s[d[0]]; $('labVal_' + d[0]).textContent = s[d[0]]; });
    $('labRepeat').checked = s.repeat;
    box.querySelectorAll('[data-tab]').forEach(b => b.setAttribute('aria-pressed', b.dataset.tab === which ? 'true' : 'false'));
    $('labNumbers').textContent = s.name + ': ' + SLIDERS.map(d => s[d[0]]).join(' / ') + (s.repeat ? ' / repeating' : ' / once');
  }

  async function send(bytes) {
    if (!driveChar) { say('labMsg', 'Connect to the train first.'); return; }
    try { await sendDrive(bytes); say('labMsg', ''); }
    catch (e) { say('labMsg', 'The train did not get that: ' + (e && e.message ? e.message : e)); }
  }

  function play() {
    const s = sounds[which];
    const notes = [[s.hz, s.a, s.hz2]];
    if (s.b > 0) { if (s.gap > 0) notes.push([0, s.gap, 0]); notes.push([s.hz, s.b, s.hz2]); }
    if (s.repeat && s.gap > 0) notes.push([0, s.gap, 0]);
    const bytes = [6, s.repeat ? 1 : 0, s.flip];
    notes.forEach(n => n.forEach(v => { bytes.push(v & 255, (v >> 8) & 255); }));
    return send(bytes);
  }

  SLIDERS.forEach(d => {
    const el = $('lab_' + d[0]);
    el.addEventListener('input', () => { sounds[which][d[0]] = parseInt(el.value, 10); show(); });
    el.addEventListener('change', () => { keep(); play(); });
  });
  $('labRepeat').addEventListener('change', () => { sounds[which].repeat = $('labRepeat').checked; keep(); show(); if (!sounds[which].repeat) send([5, 0]); });
  box.querySelectorAll('[data-tab]').forEach(b => b.addEventListener('click', () => { which = b.dataset.tab; show(); }));
  $('labPlay').addEventListener('click', play);
  $('labStop').addEventListener('click', () => send([5, 0]));
  $('labReset').addEventListener('click', () => { Object.assign(sounds[which], START[which]); keep(); show(); });
  show();
})();
