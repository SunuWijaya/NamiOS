/* The installer's window. Text always goes in as text, never as markup. */
'use strict';
{
const TOKEN = document.querySelector('meta[name="installer-token"]').content;
const $ = id => document.getElementById(id);
let scan = null, device = null, job = null, kx = null, release = null, community = null, onPhone = null;
let page = 'install', picked = null, startedWith = '';
let chosen = new Map();                 // kext name -> file id, for the image being changed
let copying = null;                     // { label, done } while dropped files are copied in

function h(tag, props, ...kids) {
  const el = document.createElement(tag);
  for (const [k, v] of Object.entries(props || {})) {
    if (v === undefined || v === null || v === false) continue;
    if (k.startsWith('on')) el.addEventListener(k.slice(2), v);
    else el.setAttribute(k, v === true ? '' : v);
  }
  el.append(...kids.flat().filter(k => k !== null && k !== undefined && k !== false));
  return el;
}
const button = (text, onclick, cls = 'btn', props = {}) => h('button', { type: 'button', class: cls, onclick, ...props }, text);
const link = (href, text) => h('a', { href, target: '_blank', rel: 'noopener' }, text);
const size = n => n >= 1e9 ? (n / 1e9).toFixed(1) + ' GB' : n >= 1e6 ? (n / 1e6).toFixed(1) + ' MB' : Math.max(1, Math.round(n / 1e3)) + ' kB';
const base = p => p.split(/[\\/]/).pop();
const plural = (n, one) => `${n} ${one}${n === 1 ? '' : 's'}`;
const busy = () => !!(job && job.running) || !!copying;

async function api(path, body) {
  const r = await fetch('/api/' + path, body === undefined ? {} : {
    method: 'POST', headers: { 'Content-Type': 'application/json', 'X-Installer-Token': TOKEN }, body: JSON.stringify(body) });
  const data = await r.json();
  if (!r.ok) throw new Error(data.error || 'The installer did not answer.');
  return data;
}

/* ---- dialogs ---- */
function ask(title, content, yes, { danger = false, phrase = '' } = {}) {
  return new Promise(done => {
    const d = $('ask');
    const go = button(yes, () => d.close('yes'), danger ? 'btn danger' : 'btn', { disabled: !!phrase });
    const typed = phrase && h('input', { type: 'text', autocomplete: 'off', oninput: e => { go.disabled = e.target.value.trim() !== phrase; } });
    d.replaceChildren(h('h2', {}, title), ...[content].flat().map(c => typeof c === 'string' ? h('p', {}, c) : c),
      ...(phrase ? [h('p', {}, h('label', {}, 'Type ', h('code', {}, phrase), ' to go on: ', typed))] : []),
      h('p', { class: 'actions' }, go, button('Cancel', () => d.close(''), 'btn quiet')));
    d.returnValue = '';
    d.onclose = () => done(d.returnValue === 'yes');
    d.showModal();
    if (danger && !phrase) d.lastChild.lastChild.focus();
  });
}
function tell(title, text) {
  const d = $('ask');
  d.replaceChildren(h('h2', {}, title), h('p', {}, text), h('p', { class: 'actions' }, button('OK', () => d.close(''))));
  d.onclose = null;
  if (!d.open) d.showModal();
}
/* Run something a button started, and say so if it fails. */
const act = fn => async (...a) => { try { await fn(...a); } catch (e) { tell('That did not work', e.message); } };
const start = (path, body = {}) => act(async () => { await api(path, body); });

/* ---- the sea: what is going on, and what to do next ---- */
const NAMES = {
  build: 'Building', release: 'Downloading NamiOS', 'platform-tools': 'Getting adb and fastboot', 'pull-device': 'Copying from the phone',
  'boot-twrp': 'Starting TWRP', 'read-phone': 'Reading the boot image', 'write-boot': 'Writing the boot image', 'ram-boot': 'Starting from memory',
  report: 'Reading the logs', 'get-kexts': 'Downloading kexts', 'flash:ram-boot': 'Starting from memory',
  'flash:push-twrp-zip': 'Copying the ZIP', 'flash:flash-full': 'Installing', 'pack-oss': 'Packing',
};
const FINISHED = {
  build: 'The system is built', release: 'NamiOS is downloaded', 'platform-tools': 'adb and fastboot are ready', 'pull-device': 'Copied from the phone',
  'boot-twrp': 'TWRP is starting', 'read-phone': 'Read from the phone', 'write-boot': 'Written, the phone restarts', 'ram-boot': 'The phone starts it now',
  report: 'The report is ready', 'get-kexts': 'The kexts are here', 'flash:ram-boot': 'The phone starts it now',
  'flash:push-twrp-zip': 'The ZIP is on the phone', 'flash:flash-full': 'Installed, the phone restarts',
};
function sea() {
  const el = $('sea'), running = busy();
  let head, sub = '', actions = [], p = 100;
  if (copying) {
    head = 'Copying your files'; sub = copying.label; p = copying.done;
  } else if (running) {
    head = NAMES[job.job_kind] || 'Working'; sub = job.message; p = job.percent;
  } else if (job && job.stage === 'error') {
    head = (NAMES[job.job_kind] || 'It') + ' did not work'; sub = job.error;
  } else if (job && job.stage === 'done' && FINISHED[job.job_kind] && !(job.job_kind === 'release' && page === 'install')) {
    head = FINISHED[job.job_kind];
    sub = job.job_kind === 'build' ? 'Next, put it on the phone.' : '';
  } else if (page === 'kexts') {
    head = 'Swap kexts'; sub = 'Add, replace or leave out drivers in a NamiOS boot image. The original image stays as it is.';
  } else if (page === 'help') {
    head = 'Help'; sub = 'Find out why a phone does not start, and where the installer keeps its files.';
  } else if (scan) {
    const missing = scan.slots.filter(s => scan.required_missing.includes(s.id));
    if (missing.length) {
      head = `${plural(missing.length, 'file')} to add`; sub = missing.map(s => s.title).join(', ');
    } else if (scan.last_build && scan.last_build.outputs.boot_img) {
      head = 'Your system is built'; sub = 'Put it on the phone below, or build it again.';
    } else {
      head = 'Ready to build'; sub = `iOS and NamiOS for the ${scan.device_model}. Your files are all here.`;
      actions = [button('Build', build)];
    }
  } else head = 'Looking at your files';
  el.classList.toggle('busy', running);
  el.style.setProperty('--p', Math.max(2, Math.min(100, p)) + '%');
  $('headline').textContent = head;
  $('subline').textContent = running && p > 0 && p < 100 ? `${sub} (${Math.round(p)}%)` : sub;
  $('main-actions').replaceChildren(...actions);
  document.title = running ? `${Math.round(p)}% ${head}` : 'NamiOS Installer';
}

/* ---- Install: files ---- */
function fileRow(s) {
  const has = s.artifacts.length > 0, ok = s.status === 'ready';
  const actions = [];
  if (s.id === 'oss_bundle' && !busy()) {
    const newer = release && !s.artifacts.some(a => a.path.includes(release.files.oss.name));
    if (release && newer) actions.push(button(`Download ${release.tag}`, start('release/get'), has ? 'btn quiet' : 'btn'));
  }
  if (s.id === 'pixel_device_unique' && device && device.mode === 'twrp' && device.matches_device)
    actions.push(button('Copy from the phone', start('pull-device'), 'btn quiet', { disabled: busy() }));
  actions.push(button(has ? 'Choose another' : 'Choose file', choose(s.title), has || s.id === 'oss_bundle' ? 'btn quiet' : 'btn'));
  const added = s.artifacts.filter(a => scan.paths.extra_paths.includes(a.path));
  return h('li', {}, h('div', {},
    h('h3', { class: ok && 'tick' }, s.title),
    h('p', {}, has ? h('span', { class: !ok && 'warn' }, s.note || base(s.artifacts[0].path)) : s.summary),
    !has && h('p', { class: 'small' }, 'For: ' + s.enables + '. ', /^https:/.test(s.where_to_get) ? link(s.where_to_get, 'Where to get it') : s.where_to_get),
    has && h('p', { class: 'small' }, s.artifacts.slice(0, 4).map((a, i) => [i ? ', ' : '', h('span', { title: a.path }, base(a.path))]).flat(),
      added.map(a => [' ', button('Remove', act(async () => take((await api('remove-path', { path: a.path })).scan)), 'linkish', { 'aria-label': 'Remove ' + base(a.path) })]).flat())),
  h('div', { class: 'actions' }, actions));
}
const choose = title => act(async () => scan.file_window ? take((await api('choose', { use: 'inputs', title })).scan) : browse());
/* Without a file window of the system's own, the browser's copies the files in. */
function browse() {
  const pick = h('input', { type: 'file', multiple: true });
  pick.onchange = act(() => copyIn([...pick.files].map(f => [f.name, f])));
  pick.click();
}

function installPage() {
  if (!scan) return;
  $('required').replaceChildren(...scan.slots.filter(s => s.required).map(fileRow));
  const more = scan.slots.filter(s => !s.required), added = more.filter(s => s.artifacts.length).length;
  $('optional').replaceChildren(...more.map(fileRow));
  $('optional-count').textContent = added ? `(${added} added)` : '';
  $('warnings').replaceChildren(...scan.warnings.map(w => h('li', {}, w)),
    ...scan.unrecognized.map(u => h('li', {}, `${base(u.path)}: ${(u.details && u.details.reason) || 'not a file the installer can use'}`)));
  $('build').disabled = busy() || !scan.can_build;
  $('build-note').textContent = `Everything happens on this computer. It needs ${Math.round(scan.disk.recommended_gb)} GB of free space while it works, and this disk has ${Math.floor(scan.disk.free_gb)} GB.`;
  const clean = $('clean');
  clean.hidden = busy() || scan.work_cache_bytes < 5e7;
  clean.textContent = `Delete temporary files (${size(scan.work_cache_bytes)})`;
  phoneSteps();
}
const build = act(async () => {
  await api('build', {
    partition: $('opt-partition').value, apfs_size_gb: Number($('opt-size').value), enable_touchid: $('opt-touchid').checked,
    make_twrp_zip: $('opt-zip').checked, make_sparse_img: $('opt-sparse').checked, keep_raw_apfs: $('opt-raw').checked,
    auto_clean: $('opt-clean').checked, extra_bootargs: $('opt-args').value,
  });
  scrollTo({ top: 0 });
});

/* ---- Install: the phone ---- */
function phoneSays() {
  if (!device) return 'Looking for the phone.';
  if (!device.adb_available && !device.fastboot_available) return 'The installer needs Google\'s adb and fastboot to talk to the phone.';
  if (!device.connected) return 'No phone found. Hold volume down and power until the phone shows its start menu (fastboot mode), then connect it with a USB cable.' + (device.hint ? ' ' + device.hint : '');
  if (!device.matches_device) return `The connected phone is "${device.product || 'unknown'}", and this installer is for the ${scan.device_model} (${scan.device}).`;
  if (device.mode === 'fastboot' && device.unlocked === false) return 'The phone\'s bootloader is locked. Unlock it first; that erases the phone.';
  return `${scan.device_model}, ${{ fastboot: 'in fastboot mode', twrp: 'in TWRP', android: 'running Android' }[device.mode]}.`;
}
const usable = mode => device && device.connected && device.matches_device && device.mode === mode && device.unlocked !== false && !busy();

function getTools() {
  return button('Get adb and fastboot', act(async () => {
    const yes = await ask('Download from Google?', h('p', {}, 'adb and fastboot are part of Google\'s Android platform-tools, under Google\'s own terms. ',
      link(scan.platform_tools_terms, 'Read the terms'), '. The installer keeps them in its own folder.'), 'I accept, download');
    if (yes) await api('platform-tools', { agreed: true });
  }), 'btn', { disabled: busy() });
}
function phoneSteps() {
  $('phone-line').textContent = phoneSays();
  const outs = (scan.last_build && scan.last_build.outputs) || {}, part = (scan.last_build && scan.last_build.partition) || 'userdata';
  const twrp = scan.slots.some(s => s.id === 'twrp_img' && s.artifacts.length);
  if (device && !device.adb_available && !device.fastboot_available) return $('phone-steps').replaceChildren(h('p', { class: 'actions' }, getTools()));
  if (!outs.boot_img) return $('phone-steps').replaceChildren(h('p', {}, 'Build the system first.'));
  const install = usable('twrp') && (outs.twrp_zip || outs.rootfs_img) || usable('fastboot') && outs.sparse_img;
  $('phone-steps').replaceChildren(h('ol', { class: 'steps' },
    h('li', {}, h('p', {}, h('b', {}, 'Test the kernel. '), 'The phone starts it from memory, and nothing is written. You should see the swimming fish and then the kernel\'s text. iOS itself starts only after step 3.'),
      button('Start from memory', start('flash', { mode: 'ram-boot' }), 'btn quiet', { disabled: !usable('fastboot') })),
    h('li', {}, h('p', {}, h('b', {}, 'Start TWRP. '), twrp ? 'It also runs from memory. Go back to fastboot mode first.' : 'Add a TWRP image to your optional files, or start TWRP yourself.'),
      button('Start TWRP', start('boot-twrp'), 'btn quiet', { disabled: !usable('fastboot') || !twrp })),
    h('li', {}, h('p', {}, h('b', {}, 'Install. '), `Writes iOS to ${part} and NamiOS to the boot partition. `, h('b', {}, 'Everything on that partition is erased.')),
      h('p', { class: 'actions' }, button('Install', act(async () => {
        const yes = await ask(`Erase ${part} and install?`, [`This erases the partition ${part} on the connected ${scan.device_model}` + (part === 'userdata' ? ', with all of Android\'s apps, photos and settings.' : '.'),
          'It also replaces the boot image of the slot in use. The bootloader, modem and other firmware are not touched.'], 'Erase and install', { danger: true, phrase: `FLASH ${part}` });
        if (yes) await api('flash', { mode: 'flash-full', confirmed: true });
      }), 'btn danger', { disabled: !install }),
      outs.twrp_zip && button('Copy the ZIP to the phone', start('flash', { mode: 'push-twrp-zip' }), 'btn quiet', { disabled: !usable('twrp') && !usable('android') }),
      button('Show the files', start('show-folder', { which: 'output' }), 'btn quiet')))));
}

/* ---- Kexts ---- */
const about = name => (kx.about[name]) || {};
const kind = name => 'k-' + (['base', 'soc', 'periph', 'data'].includes(about(name).kind) ? about(name).kind : 'other');
const file = id => kx.files.find(f => f.id === id);
const original = name => kx.image && kx.image.kexts.find(k => k.name === name);

async function loadKexts(image = '') {
  kx = await api('kexts' + (image ? '?image=' + encodeURIComponent(image) : ''));
  chosen = new Map((kx.image ? kx.image.kexts : []).map(k => [k.name, k.file]));
  startedWith = signature();
  if (picked && !names().includes(picked)) picked = null;
  render();
}
const names = () => [...new Set([...chosen.keys(), ...(kx.image ? kx.image.kexts.map(k => k.name) : []), ...kx.files.map(f => f.name)])].sort();

function brick(name, cls = '') {
  return h('button', { type: 'button', class: `${kind(name)} ${cls}`, 'aria-pressed': String(picked === name), onclick: () => { picked = name; render(); } }, name);
}
function kextsPage() {
  if (!kx) return;
  const img = kx.image, all = names();
  const other = act(async () => { const r = await api('choose', { use: 'image', title: 'Choose a NamiOS boot image' }); if (r.path) await loadKexts(r.path); });
  const options = [...kx.images];
  if (img && !options.some(o => o.path === img.path)) options.unshift(img);
  $('image-row').replaceChildren(...[
    options.length ? h('label', { class: 'field' }, 'Boot image ', h('select', { onchange: act(async e => {
      if (changed() && !await ask('Drop your changes?', 'You have not saved the kexts you changed.', 'Drop them')) return render();
      await loadKexts(e.target.value);
    }) }, options.map(o => h('option', { value: o.path, selected: img && o.path === img.path }, o.name)))) : h('p', {}, 'Open the boot image that is on your phone, or build a system first.'),
    scan && scan.file_window && button('Open another', other, 'btn quiet'),
    button('Read from the phone', act(async () => {
      if (!usable('twrp')) throw new Error('Start TWRP on the phone and connect it. Reading changes nothing on the phone.');
      await api('kexts/read-phone', {});
    }), 'btn quiet', { disabled: busy() })].filter(Boolean));
  $('in-image').replaceChildren(...all.filter(n => chosen.has(n)).map(n => brick(n)),
    ...all.filter(n => !chosen.has(n) && original(n)).map(n => brick(n, 'gone')));
  const spare = all.filter(n => !chosen.has(n) && !original(n));
  $('spare').replaceChildren(...spare.map(n => brick(n)), ...(spare.length ? [] : [h('p', { class: 'small' }, 'No other kexts here yet.')]));
  $('kext-sources').replaceChildren(...[
    scan && button('Add kext files', act(async () => { if (!scan.file_window) return browse(); await added((await api('choose', { use: 'kexts', title: 'Choose kexts or a kext pack' })).added); })),
    release && button(`Get the kexts of ${release.tag}`, start('kexts/get'), 'btn quiet', { disabled: busy() })].filter(Boolean));
  detail(); changes(); phonePart(); communityPart();
}
async function added(list) {
  if (!list.length) return;
  const keep = changed() && new Map(chosen);
  await loadKexts(kx.image ? kx.image.path : '');
  if (keep) chosen = keep;
  picked = list[0].name;
  render();
}
function detail() {
  const el = $('kext-detail'), img = kx.image;
  if (img && !img.can_change) return el.replaceChildren(h('h3', {}, 'These drivers cannot be changed'), h('p', {}, img.why_not));
  if (!picked) return el.replaceChildren(h('p', {}, chosen.size ? 'Choose a kext to see what it does and to replace it.' : 'Kexts are NamiOS\'s drivers.'));
  const a = about(picked), now = chosen.get(picked), was = original(picked), mine = kx.files.filter(f => f.name === picked);
  const version = f => `${f.version}, ${size(f.size)}, ${f.id.slice(0, 8)}`;
  const k = (now && file(now)) || was || mine[0];
  const set = id => { chosen.set(picked, id); render(); };
  const bits = [h('h3', {}, picked), h('p', {}, a.description || 'Not one of the kexts NamiOS brings along.'),
    h('p', { class: 'small' }, `Version ${k.version}, for kernel interface ${k.abi}.` + (a.depends && a.depends.length ? ` Needs ${a.depends.join(', ')}.` : ''))];
  if (img && k.abi !== img.abi) bits.push(h('p', { class: 'warn' }, `This image's kernel has interface ${img.abi}, so it cannot use this kext.`));
  if (was && !was.file) bits.push(h('p', { class: 'warn' }, 'The file this kext was linked from is not here. To save the image, use another build of it below, get the release\'s kexts, or leave it out.'));
  if (mine.length > 1 || (mine.length && chosen.has(picked) && !now))
    bits.push(h('label', { class: 'field' }, 'Use ', h('select', { onchange: e => set(e.target.value) },
      !now && h('option', { value: '', selected: true, disabled: true }, 'choose a build'),
      mine.map(f => h('option', { value: f.id, selected: f.id === now }, version(f) + (was && f.id === was.file ? ' (in the image)' : ''))))));
  if (img) bits.push(h('p', { class: 'actions gap' }, chosen.has(picked)
    ? button(was ? 'Leave it out' : 'Do not add it', () => { chosen.delete(picked); render(); }, 'btn quiet')
    : button(was ? 'Put it back' : 'Add to the image', () => set((was && was.file) || (mine[0] && mine[0].id) || null), 'btn', { disabled: !was && !mine.length })));
  el.replaceChildren(...bits);
}
const signature = () => JSON.stringify([...chosen].sort((a, b) => a[0] < b[0] ? -1 : 1));
const changed = () => !!kx && !!kx.image && startedWith !== signature();
function changes() {
  const el = $('changes'), img = kx.image;
  el.hidden = !img || !img.can_change;
  if (el.hidden) return;
  const writeIt = async () => {
    const yes = await ask('Write this boot image?', [`It replaces the boot image of the slot in use on the connected ${kx.model}. iOS and your data stay.`,
      device && device.mode === 'twrp' ? 'The installer saves the phone\'s present boot image on this computer first.' : 'In fastboot mode the installer cannot save the present image first; in TWRP it can.',
      'Have you started it from memory yet? If it fails there, a restart brings the old image back. After writing, it does not.'], 'Write it', { danger: true });
    if (yes) await api('kexts/start', { image: img.path, write: true, confirmed: true });
  };
  if (!changed()) {
    return el.replaceChildren(h('h2', {}, 'Use this image'), h('p', {}, h('b', {}, 'Start it from memory first. '), 'Then nothing is written, and a restart brings back what is installed. ' + phoneSays()),
      h('p', { class: 'actions' }, device && !device.fastboot_available ? getTools() : button('Start from memory', start('kexts/start', { image: img.path }), 'btn', { disabled: !usable('fastboot') }),
        button('Write to the phone', act(writeIt), 'btn quiet', { disabled: !usable('fastboot') && !usable('twrp') })));
  }
  const out = img.kexts.filter(k => !chosen.has(k.name)).map(k => k.name), fresh = [...chosen.keys()].filter(n => !original(n));
  const other = img.kexts.filter(k => chosen.has(k.name) && chosen.get(k.name) !== k.file).map(k => k.name);
  const lost = [...chosen].filter(([, id]) => !id).map(([n]) => n);
  const without = new Map();
  for (const n of chosen.keys()) for (const d of about(n).depends || []) if (!chosen.has(d)) without.set(d, [...(without.get(d) || []), n]);
  const needs = [...without].map(([d, who]) => `Without ${d}, ${who.length > 1 ? 'these will' : 'this will'} not work: ${who.join(', ')}`);
  el.replaceChildren(h('h2', {}, 'Your changes'), h('ul', { class: 'notes' },
    out.length > 0 && h('li', {}, 'Left out: ' + out.join(', ')), fresh.length > 0 && h('li', {}, 'Added: ' + fresh.join(', ')), other.length > 0 && h('li', {}, 'Another build: ' + other.join(', ')),
    needs.map(n => h('li', { class: 'warn' }, n)), lost.length > 0 && h('li', { class: 'warn' }, 'No file here for: ' + lost.join(', '))),
  h('p', { class: 'actions' }, button('Save as a new image', act(async () => {
    const r = await api('kexts/save', { image: img.path, files: [...chosen.values()] });
    await loadKexts(r.image.path);
  }), 'btn', { disabled: lost.length > 0 || busy() }), button('Undo', () => loadKexts(img.path), 'btn quiet')));
}
function phonePart() {
  const el = $('on-phone'), s = onPhone && onPhone.state;
  if (s !== 'ok') {
    return el.replaceChildren(h('p', {}, !onPhone ? 'Asking the phone.'
      : s === 'old' ? 'A phone with NamiOS is connected, but its version cannot tell which kexts it runs. Start TWRP and choose "Read from the phone" instead.'
      : s === 'silent' ? 'The phone\'s USB network is there, but nothing answers. It may still be starting.'
      : 'When a phone that runs NamiOS is connected by USB, its kexts show here.'));
  }
  const k = onPhone.kernel, same = kx.image && onPhone.image === kx.image.path;
  el.replaceChildren(h('p', {}, `The phone runs iOS ${k.version || ''} with ${plural(onPhone.kexts.length, 'kext')}. `,
    same ? 'It is the image that is open above.' : onPhone.image ? 'It runs another image from this computer.' : 'Its boot image is not on this computer. Read it in TWRP to change it.'),
  h('div', { class: 'deep boxed' }, h('div', { class: 'bricks' }, onPhone.kexts.map(x => h('button', { type: 'button', class: kind(x.name) + (x.state && x.state !== 'loaded' ? ' gone' : ''), title: `${x.version || ''} ${x.state || ''}`,
    onclick: () => { picked = x.name; if (!names().includes(picked)) picked = null; render(); } }, x.name)))),
  onPhone.image && !same && h('p', { class: 'actions gap' }, button('Open that image', act(() => loadKexts(onPhone.image)))) || '');
}
function communityPart() {
  const el = $('community');
  if (!community || !community.length) return el.replaceChildren(h('p', {}, community ? 'None yet.' : 'Looking.'));
  const code = (kx.image && kx.image.device) || (scan && scan.device);
  el.replaceChildren(h('ul', { class: 'files' }, community.filter(k => k.devices.includes('any') || k.devices.includes(code)).map(k => h('li', {}, h('div', {},
    h('h3', {}, `${k.name} ${k.version}`), h('p', {}, k.description),
    h('p', { class: 'small' }, `By ${k.author}. ${k.license}. Tested: ${k.verification}.` + (k.replaces ? ` Use it instead of ${k.replaces}. ` : ' '), link(k.source, 'Source code'))),
  h('div', { class: 'actions' }, button('Download', start('kexts/get', { community: k.name }), 'btn quiet', { disabled: busy() }))))));
}

/* ---- Help ---- */
function helpPage() {
  if (!scan) return;
  $('report').disabled = busy();
  $('folders').replaceChildren(...[['Your files', scan.paths.inputs_dir, 'inputs'], ['What it builds', scan.paths.output_dir, 'output'], ['Temporary files', scan.paths.work_dir]].map(([t, p, which]) =>
    h('div', {}, h('dt', {}, t), h('dd', {}, h('code', {}, p), which && [' ', button('Show', start('show-folder', { which }), 'linkish', { 'aria-label': 'Show the folder: ' + t })]))));
  const have = device && device.adb_available && device.fastboot_available;
  $('tools').replaceChildren(h('p', {}, have ? 'Both are on this computer.' : 'The installer uses Google\'s tools to talk to the phone.'), ...(have || !device ? [] : [getTools()]));
  const r = job && job.job_kind === 'report' && job.result;
  $('report-result').replaceChildren(...(r ? [h('h3', { class: 'gap' }, r.verdict), h('ul', {}, (r.advice || []).map(a => h('li', {}, a))),
    h('p', {}, 'Saved as ', h('code', {}, r.report), '. Read it before you attach it to a GitHub issue.')] : []));
}

/* ---- everything ---- */
function render() {
  page = ['kexts', 'help'].includes(location.hash.slice(1)) ? location.hash.slice(1) : 'install';
  for (const p of ['install', 'kexts', 'help']) $('page-' + p).hidden = p !== page;
  for (const a of document.querySelectorAll('.nav a')) a.toggleAttribute('aria-current', a.hash.slice(1) === page);
  sea();
  // Rebuilding the page must not take the keyboard focus away from a button that is still there
  const at = document.activeElement, key = at && at !== document.body && !at.id ? [at.tagName, at.textContent, at.getAttribute('aria-label')].join('|') : '';
  ({ install: installPage, kexts: kextsPage, help: helpPage })[page]();
  if (key && !document.body.contains(at)) for (const b of document.querySelectorAll('button, select')) if ([b.tagName, b.textContent, b.getAttribute('aria-label')].join('|') === key) { b.focus(); break; }
  if (key && document.activeElement === document.body && page === 'kexts') { const b = document.querySelector('.bricks [aria-pressed=true]'); if (b) b.focus(); }
}
function take(newScan) { scan = newScan; $('footer').textContent = `Version ${scan.installer_version}. The installer contains no Apple, Google or Qualcomm files, and sends nothing about you or your phone.`; render(); }

async function askDevice() {
  if (document.hidden || busy()) return;
  const before = JSON.stringify([device, onPhone]);
  try {
    device = await api('device');
    if (page === 'kexts' && kx) onPhone = await api('phone');
  } catch { return; }
  if (JSON.stringify([device, onPhone]) !== before) render();
}
async function openPage() {
  render();
  if (page !== 'kexts') return;
  if (!kx) await loadKexts();
  askDevice();
  if (!community) { community = (await api('community')).community; render(); }
}

/* ---- dropped files ---- */
async function filesIn(items) {
  const out = [];
  const read = (entry, prefix) => new Promise(done => {
    if (entry.isFile) return entry.file(f => { out.push([prefix + f.name, f]); done(); }, done);
    const reader = entry.createReader();
    const more = () => reader.readEntries(async list => {
      if (!list.length) return done();
      for (const e of list) await read(e, prefix + entry.name + '/');
      more();
    }, done);
    more();
  });
  await Promise.all([...items].map(i => i.webkitGetAsEntry && i.webkitGetAsEntry()).filter(Boolean).map(e => read(e, '')));
  return out;
}
async function copyIn(list) {
  const total = list.reduce((n, [, f]) => n + f.size, 0) || 1, toKexts = page === 'kexts', got = [];
  let before = 0;
  try {
    for (const [name, f] of list) {
      copying = { label: name, done: 100 * before / total };
      render();
      const answer = await new Promise((ok, fail) => {
        const x = new XMLHttpRequest();
        x.open('POST', `/api/upload?filename=${encodeURIComponent(name)}${toKexts ? '&to=kexts' : ''}`);
        x.setRequestHeader('X-Installer-Token', TOKEN);
        x.upload.onprogress = e => { copying.done = 100 * (before + e.loaded) / total; sea(); };
        x.onload = () => { const r = JSON.parse(x.responseText); x.status < 300 ? ok(r) : fail(new Error(r.error)); };
        x.onerror = () => fail(new Error(`${name} could not be copied.`));
        x.send(f);
      });
      before += f.size;
      if (answer.scan) scan = answer.scan;
      got.push(...(answer.added || []));
    }
  } finally { copying = null; render(); }
  if (toKexts) await added(got);
}
let over = 0;
addEventListener('dragenter', e => { e.preventDefault(); over++; $('drop').hidden = busy(); });
addEventListener('dragleave', () => { if (--over <= 0) { over = 0; $('drop').hidden = true; } });
addEventListener('dragover', e => e.preventDefault());
addEventListener('drop', act(async e => {
  e.preventDefault(); over = 0; $('drop').hidden = true;
  if (busy()) return;
  const list = await filesIn(e.dataTransfer.items);
  if (list.length) await copyIn(list);
}));

/* ---- what the installer reports while it works ---- */
function log(lines) {
  const el = $('log'), end = el.scrollHeight - el.scrollTop - el.clientHeight < 40;
  el.append(lines.map(l => l + '\n').join(''));
  if (end) el.scrollTop = el.scrollHeight;
}
async function finished() {
  scan = await api('status');
  device = await api('device').catch(() => device);
  if (job.stage === 'done' && job.job_kind === 'read-phone') return loadKexts(job.result.path);
  if (job.stage === 'done' && job.job_kind === 'get-kexts') return added(job.result.added);
  if (kx && job.job_kind === 'build') await loadKexts();
  render();
}
function listen() {
  const events = new EventSource('/api/events');
  events.onmessage = act(async m => {
    const e = JSON.parse(m.data);
    if (e.type === 'snapshot') { job = e.job; $('log').textContent = ''; log(job.logs); render(); return; }
    if (e.type === 'log') return log([e.line]);
    if (e.type === 'start') { job = { running: true, job_kind: e.job_kind, stage: 'starting', percent: 0, message: '' }; $('log').textContent = ''; return render(); }
    if (e.type === 'stage') { Object.assign(job, { stage: e.stage, percent: e.percent, message: e.message }); return sea(); }
    Object.assign(job, { running: false, stage: e.type, result: e.result, error: e.error });
    render();
    $('headline').focus({ preventScroll: true });
    await finished();
  });
  events.onerror = () => { $('headline').textContent = 'The installer has stopped'; $('subline').textContent = 'Start the program again.'; };
}

$('build').addEventListener('click', build);
$('clean').addEventListener('click', act(async () => take((await api('clean-work', {})).scan)));
$('report').addEventListener('click', act(() => api('report', { screen: $('screen').value })));
$('path-form').addEventListener('submit', act(async e => {
  e.preventDefault();
  take((await api('add-path', { path: $('path').value })).scan);
  $('path').value = '';
}));
addEventListener('hashchange', act(async () => { if (job && !job.running) job.stage = 'seen'; scrollTo(0, 0); await openPage(); }));
listen();
act(async () => { take(await api('status')); await openPage(); askDevice(); })();
api('release').then(r => { release = r.release; render(); }, () => {});
setInterval(askDevice, 5000);
}
