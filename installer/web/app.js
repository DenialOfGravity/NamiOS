/* The installer's window. Text always goes in as text, never as markup. */
'use strict';
{
const TOKEN = document.querySelector('meta[name="installer-token"]').content;
const $ = id => document.getElementById(id);
let scan = null, device = null, job = null, kx = null, release = null, community = null, onPhone = null;
let page = 'install', picked = null;    // picked: { side, name } of a kext
let toWrite = '', gotKexts = null;      // the saved image to write, the last download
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
  if (!r.ok) throw new Error(data.error || 'No response from the installer.');
  return data;
}

/* ---- dialogs ---- */
function ask(title, content, yes, { danger = false, phrase = '' } = {}) {
  return new Promise(done => {
    const d = $('ask');
    const go = button(yes, () => d.close('yes'), danger ? 'btn danger' : 'btn', { disabled: !!phrase });
    const typed = phrase && h('input', { type: 'text', autocomplete: 'off', oninput: e => { go.disabled = e.target.value.trim() !== phrase; } });
    d.replaceChildren(h('h2', {}, title), ...[content].flat().map(c => typeof c === 'string' ? h('p', {}, c) : c),
      ...(phrase ? [h('p', {}, h('label', {}, 'Type ', h('code', {}, phrase), ' to confirm: ', typed))] : []),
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
const act = fn => async (...a) => { try { await fn(...a); } catch (e) { tell('Error', e.message); } };
const start = (path, body = {}) => act(async () => { await api(path, body); });

/* ---- the sea: what is going on, and what to do next ---- */
const NAMES = {
  build: 'Building', release: 'Downloading NamiOS', 'platform-tools': 'Downloading adb and fastboot', 'pull-device': 'Copying files from the phone',
  'boot-twrp': 'Booting TWRP', 'read-phone': 'Reading the boot image', 'write-boot': 'Flashing the boot image', 'ram-boot': 'Booting from RAM', 'to-fastboot': 'Rebooting to fastboot',
  report: 'Creating the report', 'device-pack': 'Creating a device pack', 'get-kexts': 'Downloading kexts', 'flash:ram-boot': 'Booting from RAM',
  'flash:push-twrp-zip': 'Copying the ZIP', 'flash:flash-full': 'Installing', 'pack-oss': 'Packing',
};
const FINISHED = {
  build: 'Build finished', release: 'NamiOS downloaded', 'platform-tools': 'adb and fastboot installed', 'pull-device': 'Files copied from the phone',
  'boot-twrp': 'TWRP is booting', 'read-phone': 'Boot image read', 'write-boot': 'Boot image flashed', 'ram-boot': 'The phone is booting', 'to-fastboot': 'The phone is in fastboot',
  report: 'Report created', 'device-pack': 'Device pack created', 'get-kexts': 'Kexts downloaded', 'flash:ram-boot': 'The phone is booting',
  'flash:push-twrp-zip': 'ZIP copied to the phone', 'flash:flash-full': 'Installation finished',
};
function sea() {
  const el = $('sea'), running = busy();
  let head, sub = '', actions = [], p = 100;
  if (copying) {
    head = 'Copying files'; sub = copying.label; p = copying.done;
  } else if (running) {
    head = NAMES[job.job_kind] || 'Working'; sub = job.message; p = job.percent;
  } else if (job && job.stage === 'error') {
    head = (NAMES[job.job_kind] || 'Task') + ' failed'; sub = job.error;
  } else if (job && job.stage === 'done' && FINISHED[job.job_kind] && !(job.job_kind === 'release' && page === 'install')) {
    head = FINISHED[job.job_kind];
    sub = job.job_kind === 'build' ? 'Next: install it on the phone.' : '';
  } else if (page === 'kexts') {
    head = 'Kexts'; sub = 'Add, remove or replace the drivers in a NamiOS boot image.';
  } else if (page === 'library') {
    head = 'Library'; sub = 'Kexts and base kernels on this computer and in the latest release.';
  } else if (page === 'help') {
    head = 'Help'; sub = 'Boot reports, tools and folders';
  } else if (scan) {
    const missing = scan.slots.filter(s => scan.required_missing.includes(s.id));
    if (missing.length) {
      head = `${plural(missing.length, 'file')} missing`; sub = missing.map(s => s.title).join(', ');
    } else if (scan.last_build && scan.last_build.outputs.boot_img) {
      head = 'Build finished'; sub = 'Install it on the phone below, or build again.';
    } else {
      head = 'Ready to build'; sub = `NamiOS for the ${scan.device_model}`;
      actions = [button('Build', build)];
    }
  } else head = 'Checking files';
  el.classList.toggle('busy', running);
  el.classList.toggle('low', page === 'kexts' || page === 'library');
  el.style.setProperty('--p', Math.max(2, Math.min(100, p)) + '%');
  $('headline').textContent = head;
  $('subline').textContent = running && p > 0 && p < 100 ? `${sub} (${Math.round(p)}%)` : sub;
  $('main-actions').replaceChildren(...actions);
  document.title = running ? `${Math.round(p)}% ${head}` : 'NamiOS Installer';
}

/* ---- the phone model everything here is for ---- */
const modelOf = code => (scan.devices.find(d => d.codename === code) || {}).model || code;
const selectPhone = code => act(async () => {
  take((await api('device/select', { codename: code })).scan);
  release = null;
  device = await api('device');
  if (kx) await loadKexts(); else render();
  if (page === 'library') loadLibrary();
  release = (await api('release')).release;
  render();
})();
/* The tested phones, and "Other": the untested ones, packs the user added, and any other phone. */
let other = '';                         // '' | 'pick': "Other" was chosen, but no model yet | 'new': a phone that is not listed
const tested = d => d.status === 'reference' || d.status === 'verified';
const GUIDE = 'https://github.com/DenialOfGravity/NamiOS/blob/main/docs/porting-to-your-device.md';
function modelField() {
  const it = scan.devices.find(d => d.selected), there = device && device.connected ? device.product : onPhone && (onPhone.kernel || {}).device || '';     // over adb or fastboot, or as iOS reports it
  const known = scan.devices.find(d => d.codename === there), strange = there && !known, more = other || (tested(it) ? '' : it.codename);
  const option = d => h('option', { value: d.codename, selected: !other && d.selected }, d.model);
  const set = act(async v => { other = ''; if (v === 'pick' || v === 'new') { other = v; render(); } else await selectPhone(v); });
  const own = scan.devices.filter(d => d.added), rest = scan.devices.filter(d => !tested(d) && !d.added);
  return [h('div', { class: 'fields' }, h('label', { class: 'field' }, 'Phone model ', h('select', { disabled: busy(), onchange: e => set(e.target.value) },
      scan.devices.filter(tested).map(option), h('option', { value: 'pick', selected: !!more }, 'Other'))),
    more && h('label', { class: 'field' }, 'Other model ', h('select', { disabled: busy(), onchange: e => set(e.target.value) },
      other === 'pick' && h('option', { value: 'pick', selected: true }, 'Select a model'),
      h('optgroup', { label: 'Untested' }, rest.map(option)), own.length > 0 && h('optgroup', { label: 'Added by you' }, own.map(option)),
      h('option', { value: 'new', selected: other === 'new' }, 'Not listed')))),
    !other && !tested(it) && h('p', { class: 'warn gap-s' }, `Untested: NamiOS has not been booted on the ${it.model}.`),
    !other && it.added && h('p', { class: 'gap-s' }, button('Remove device pack', act(async () => {
      if (await ask(`Remove the device pack for the ${it.model}?`, 'Saved images are not deleted.', 'Remove')) take((await api('devices/remove', { codename: it.codename })).scan);
    }), 'linkish', { disabled: busy() })),
    known && known !== it && h('p', { class: 'actions gap-s' }, h('span', {}, `Connected phone: ${known.model}.`),
      button(`Select ${known.model}`, () => set(there), 'btn quiet', { disabled: busy() })),
    (other === 'new' || strange) && h('div', { class: 'gap-s' }, h('p', {}, strange ? `Connected phone: ${there}. It is not in the list and needs a device pack.` : 'Phones that are not listed need a device pack.'),
      h('p', { class: 'actions' }, button('Create from connected phone', start('devices/create'), 'btn quiet', { disabled: busy() || !strange || !['twrp', 'android'].includes(device.mode) }),
        button('Add device pack', addPack, 'btn quiet', { disabled: busy() }), h('a', { class: 'btn quiet', href: GUIDE, target: '_blank', rel: 'noopener' }, 'Porting guide')),
      h('p', { class: 'small' }, 'Creating a pack requires TWRP, or Android with root. It only reads from the phone. A pack is a folder with device.toml and kexts.toml.'))].filter(Boolean);
}
const addPack = act(async () => {
  let path = '';
  if (!scan.file_window) {
    const field = h('input', { type: 'text', autocomplete: 'off', spellcheck: 'false' });
    if (!await ask('Add device pack', h('label', { class: 'field' }, 'Folder ', field), 'Add') || !(path = field.value.trim())) return;
  }
  const r = await api('devices/add', { path });
  if (r.added) { other = ''; take(r.scan); }
});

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
    !has && h('p', { class: 'small' }, 'Needed for: ' + s.enables + '. ', /^https:/.test(s.where_to_get) ? link(s.where_to_get, 'Where to get it') : s.where_to_get),
    has && h('p', { class: 'small' }, s.artifacts.slice(0, 4).map((a, i) => [i ? ', ' : '', h('span', { title: a.path }, base(a.path))]).flat(),
      added.map(a => [' ', button('Remove', act(async () => take((await api('remove-path', { path: a.path })).scan)), 'linkish', { 'aria-label': 'Remove ' + base(a.path) })]).flat())),
  h('div', { class: 'actions' }, actions));
}
const choose = title => act(async () => scan.file_window ? take((await api('choose', { use: 'inputs', title })).scan) : browse());
/* Without a file window of the system's own, the browser's copies the files in. */
function browse(asInput = false) {
  const pick = h('input', { type: 'file', multiple: true });
  pick.onchange = act(() => copyIn([...pick.files].map(f => [f.name, f]), asInput));
  pick.click();
}

function installPage() {
  if (!scan) return;
  $('model').replaceChildren(...modelField());
  $('required').replaceChildren(...scan.slots.filter(s => s.required).map(fileRow));
  const more = scan.slots.filter(s => !s.required), added = more.filter(s => s.artifacts.length).length;
  $('optional').replaceChildren(...more.map(fileRow));
  $('optional-count').textContent = added ? `(${added} added)` : '';
  $('warnings').replaceChildren(...scan.warnings.map(w => h('li', {}, w)),
    ...scan.unrecognized.map(u => h('li', {}, `${base(u.path)}: ${(u.details && u.details.reason) || 'unsupported file'}`)));
  $('build').disabled = busy() || !scan.can_build;
  $('build-note').textContent = `Requires ${Math.round(scan.disk.recommended_gb)} GB of free disk space. Available: ${Math.floor(scan.disk.free_gb)} GB.`;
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
const usable = mode => device && device.connected && device.matches_device && device.mode === mode && device.unlocked !== false && !busy();
const startable = () => ['fastboot', 'twrp', 'android'].some(usable) || ready('ios');   // the installer restarts the phone into fastboot itself

function getTools() {
  return button('Download adb and fastboot', act(async () => {
    const yes = await ask('Download adb and fastboot?', h('p', {}, 'These tools are part of Google\'s Android platform-tools and are subject to Google\'s terms. ',
      link(scan.platform_tools_terms, 'Read the terms')), 'Accept and download');
    if (yes) await api('platform-tools', { agreed: true });
  }), 'btn', { disabled: busy() });
}
function phoneSteps() {
  phoneBar($('phone-line'));
  const outs = (scan.last_build && scan.last_build.outputs) || {}, part = (scan.last_build && scan.last_build.partition) || 'userdata';
  const twrp = scan.slots.some(s => s.id === 'twrp_img' && s.artifacts.length);
  if (device && !device.adb_available && !device.fastboot_available) return $('phone-steps').replaceChildren(h('p', { class: 'actions' }, getTools()));
  if (!outs.boot_img) return $('phone-steps').replaceChildren(h('p', {}, 'Build the system first.'));
  const ramless = scan.payload_partition !== 'boot';     // NamiOS is not in the boot image: fastboot cannot start it from RAM
  const install = usable('twrp') && (outs.twrp_zip || outs.rootfs_img) || usable('fastboot') && outs.sparse_img;
  $('phone-steps').replaceChildren(h('ol', { class: 'steps' },
    h('li', {}, h('p', {}, h('b', {}, 'Test the kernel. '), 'Boots the image from RAM without writing to the phone. The fish logo should appear, followed by the kernel log. iOS starts only after step 3.'),
      ramless && h('p', { class: 'small' }, `Not available on the ${scan.device_model}.`),
      button('Boot from RAM', start('flash', { mode: 'ram-boot' }), 'btn quiet', { disabled: !startable() || ramless })),
    h('li', {}, h('p', {}, h('b', {}, 'Boot TWRP. '), twrp ? 'Also runs from RAM. After the kernel test, hold volume down and power to return to fastboot.' : 'Add a TWRP image under Optional files, or boot TWRP yourself.'),
      button('Boot TWRP', start('boot-twrp'), 'btn quiet', { disabled: !startable() || usable('twrp') || !twrp })),
    h('li', {}, h('p', {}, h('b', {}, 'Install. '), `Writes iOS to ${part} and NamiOS to the ${ramless ? `boot and ${scan.payload_partition} partitions` : 'boot partition'}. `, h('b', {}, `This erases ${part}.`)),
      h('p', { class: 'actions' }, button('Install', act(async () => {
        const yes = await ask(`Erase ${part} and install?`, [`This erases the ${part} partition on the connected ${scan.device_model}` + (part === 'userdata' ? ', including all Android apps, photos and settings.' : '.'),
          `It also replaces the ${ramless ? `boot and ${scan.payload_partition} images` : 'boot image'} in the active slot. The bootloader, modem and other firmware are not changed.`], 'Erase and install', { danger: true, phrase: `FLASH ${part}` });
        if (yes) await api('flash', { mode: 'flash-full', confirmed: true });
      }), 'btn danger', { disabled: !install }),
      outs.twrp_zip && button('Copy the ZIP to the phone', start('flash', { mode: 'push-twrp-zip' }), 'btn quiet', { disabled: !usable('twrp') && !usable('android') }),
      button('Open folder', start('show-folder', { which: 'output' }), 'btn quiet')))));
}

/* ---- the phone: what it runs now, and restarting it ---- */
const STATES = { looking: 'Checking', none: 'Not connected', ios: 'In iOS', android: 'In Android', twrp: 'In TWRP', fastboot: 'In fastboot' };
const mode = () => !device ? 'looking' : device.connected ? device.mode : onPhone && onPhone.usb ? 'ios' : 'none';
const online = () => mode() === 'ios' && onPhone.state !== 'none';          // iOS can be asked over the USB network
const ready = (...modes) => !busy() && modes.includes(mode()) && (mode() === 'ios' ? online() : device.known && device.unlocked !== false);
const STARTS = ['fastboot', 'twrp', 'android', 'ios'];                      // from the others the installer restarts it into fastboot
const phoneModel = () => device && device.model || (onPhone && kx && kx.phones[(onPhone.kernel || {}).device] || {}).model || '';

function phoneBar(el) {
  const m = mode(), twrp = scan && scan.slots.some(s => s.id === 'twrp_img' && s.artifacts.length);
  const noTools = device && !device.adb_available && !device.fastboot_available;
  const hint = noTools ? 'adb and fastboot are required to connect to the phone.'
    : m === 'none' ? 'Connect the phone with a USB cable. To enter fastboot manually, hold volume down and power.' + (device.hint ? ' ' + device.hint : '')
    : m === 'ios' && !online() ? 'iOS cannot be rebooted from this computer. To enter fastboot, hold volume down and power.'
    : device && device.connected && !device.known ? `Unsupported phone (${device.product || 'unknown model'}).`
    : device && device.unlocked === false ? 'The bootloader is locked. Unlock it first. Unlocking erases the phone.' : '';
  const toTwrp = act(async () => {
    if (!twrp) {
      const yes = await ask('TWRP image required', h('p', {}, 'Download the TWRP image for your phone from ', link('https://twrp.me/Devices/', 'twrp.me'), ', then select the file.'), 'Choose file');
      if (!yes) return;
      if (!scan.file_window) return browse(true);
      take((await api('choose', { use: 'inputs', title: 'Choose a TWRP image' })).scan);
      if (!scan.slots.some(s => s.id === 'twrp_img' && s.artifacts.length)) throw new Error(`This is not a TWRP image for the ${scan.device_model}. Expected a file such as twrp-3.7.0-${scan.device}.img.`);
    }
    await api('boot-twrp', {});
  });
  el.replaceChildren(h('div', { class: 'phone-bar' },
    h('div', {}, h('b', { class: 'phone-name' }, phoneModel() || 'Your phone'), h('span', { class: `state s-${m}`, role: 'status' }, STATES[m])),
    h('div', { class: 'actions' }, noTools ? getTools() : [
      button('Reboot to fastboot', start('phone/fastboot'), 'btn quiet', { disabled: !ready('twrp', 'android', 'ios') }),
      button('Reboot to TWRP', toTwrp, 'btn quiet', { disabled: !ready('fastboot', 'android', 'ios') || !!(device.connected && !device.matches_device) })])),
  hint && h('p', { class: 'small phone-hint' }, hint) || '');
}

/* ---- Kexts ---- */
const about = name => kx.about[name] || {};
const kind = name => 'k-' + (['base', 'soc', 'periph', 'data'].includes(about(name).kind) ? about(name).kind : 'other');
const file = id => kx.files.find(f => f.id === id);
const when = t => new Date(t * 1000).toLocaleString(undefined, { day: 'numeric', month: 'short', hour: '2-digit', minute: '2-digit' });
const stem = name => name.replace(/\.img$/i, '');
const REPO = 'https://github.com/DenialOfGravity/NamiOS/tree/main/kexts';

/* Two places to change kexts: an image on this computer, and the one on the phone. */
const newBench = side => ({ side, img: null, chosen: new Map(), was: '', name: '',      // chosen: kext name -> file id, null = as it is in the image
  input: h('input', { type: 'text', autocomplete: 'off', spellcheck: 'false', id: 'name-' + side, maxlength: 100, oninput: e => { benches[side].name = e.target.value; } }) });
const benches = { pc: newBench('pc'), phone: newBench('phone') };
const signature = b => JSON.stringify([...b.chosen].sort((x, y) => x[0] < y[0] ? -1 : 1));
const changed = b => !!b.img && b.was !== signature(b);
const original = (b, name) => b.img && b.img.kexts.find(k => k.name === name);
const files = b => ({ image: b.img.path, files: [...b.chosen.values()].filter(Boolean), keep: [...b.chosen].filter(([, id]) => !id).map(([n]) => n) });

function put(side, img, fresh) {
  const b = benches[side];
  if (!fresh && img && b.img && b.img.path === img.path && changed(b)) { b.img = img; return; }      // the changes stay
  if (!img || !b.img || b.img.path !== img.path || fresh) b.name = '';
  b.img = img;
  b.chosen = new Map((img ? img.kexts : []).map(k => [k.name, k.file]));
  b.was = signature(b);
  if (picked && picked.side === side && !(img && (original(b, picked.name) || kx.files.some(f => f.name === picked.name)))) picked = null;
}
let loading = Promise.resolve();        // one after the other: an older answer must not replace a newer one
function loadKexts(image, fresh = false) {
  return loading = loading.catch(() => {}).then(() => loadNow(image, fresh));
}
async function loadNow(image, fresh) {
  const q = new URLSearchParams({ image: image || (benches.pc.img ? benches.pc.img.path : ''), phone: (device && device.phone) || '',
    running: onPhone && onPhone.state === 'ok' ? onPhone.image || '-' : '' });
  kx = await api('kexts?' + q);
  put('pc', kx.image, fresh);
  put('phone', kx.phone_image, false);
  if (![...kx.images, ...kx.backups].some(i => i.path === toWrite)) toWrite = '';
  render();
}
async function added(list) {
  await loadKexts();
  if (page === 'library') return loadLibrary();
  if (list.length === 1 && benches.pc.img) picked = { side: 'pc', name: list[0].name };
  render();
}

/* What a phone uses and the image lacks. A community kext counts for the one it replaces and for its category. */
const dead = list => list.length > 1 ? 'These features will not work.' : 'This feature will not work.';
const myPhone = () => (device && device.known && device.product) || (onPhone && kx.phones[(onPhone.kernel || {}).device] && onPhone.kernel.device) || scan.device;
function lacking(names, code) {
  const p = kx.phones[code];
  if (!p) return [];
  const extra = (community || []).filter(k => names.includes(k.name)), covers = c => extra.some(k => k.category === c);
  const strangers = names.filter(n => !kx.about[n] && !extra.some(k => k.name === n));
  const out = p.kexts.filter(n => !names.includes(n) && !extra.some(k => k.replaces === n || k.category && k.category === about(n).category));
  const none = p.missing.filter(m => !covers(m.category));
  const maybe = strangers.length ? ` ${strangers.join(', ')} may provide this.` : '';
  return [out.length > 0 && `Not in this image: ${out.map(n => about(n).feature ? `${about(n).feature} (${n})` : n).join(', ')}. ${dead(out)}${maybe}`,
    none.length > 0 && `No kext available for the ${p.model}: ${none.map(m => `${m.feature} (${m.chip})`).join(', ')}. ${dead(none)}${maybe}`].filter(Boolean);
}
function broken(names) {
  const without = new Map();
  for (const n of names) for (const d of about(n).depends || []) if (!names.includes(d)) without.set(d, [...(without.get(d) || []), n]);
  return [...without].map(([d, who]) => `${d} is missing. Required by ${who.join(', ')}.`);
}
const warnings = (names, code) => [...lacking(names, code), ...broken(names)];
const warned = list => list.length > 0 && h('div', { class: 'missing' }, h('b', {}, 'Missing kexts'), h('ul', {}, list.map(t => h('li', {}, t))));

/* A name that says what is in it; the user can write another. */
function suggest(b) {
  const code = b.img.device || 'namios', names = [...b.chosen.keys()], all = (kx.phones[code] || { kexts: b.img.kexts.map(k => k.name) }).kexts;
  const out = all.filter(n => !names.includes(n)), more = names.filter(n => !all.includes(n)), d = new Date(), two = n => String(n).padStart(2, '0');
  const what = [out.length > 2 ? `${names.length}-kexts` : out.length ? 'without-' + out.join('-') : more.length ? '' : 'all-kexts', more.length > 2 ? `${more.length}-more` : more.length && 'with-' + more.join('-')].filter(Boolean);
  return [code, ...what, `${d.getFullYear()}${two(d.getMonth() + 1)}${two(d.getDate())}-${two(d.getHours())}${two(d.getMinutes())}`].join('-').slice(0, 100);
}
function nameField(b) {
  if (!b.name && document.activeElement !== b.input) b.input.value = suggest(b);
  return h('label', { class: 'field' }, 'Name ', b.input);
}
const nameOf = b => b.input.value.trim() || suggest(b);

function brick(b, name, cls = '') {
  return h('button', { type: 'button', class: `${kind(name)} ${cls}`, 'aria-pressed': String(!!picked && picked.side === b.side && picked.name === name),
    onclick: () => { picked = { side: b.side, name }; render(); } }, name);
}
function detail(b) {
  if (!picked || picked.side !== b.side) return h('p', { class: 'small' }, 'Select a kext to view, remove or replace it.');
  const name = picked.name, a = about(name), now = b.chosen.get(name), was = original(b, name), mine = kx.files.filter(f => f.name === name);
  const version = f => `${f.version}, ${size(f.size)}, ${f.id.slice(0, 8)}`;
  const k = (now && file(now)) || was || mine[0];
  if (!k) return '';
  const set = id => { b.chosen.set(name, id); render(); };
  const inside = was && !was.file;                      // no file of it here: it can stay as it is in the image
  return h('div', { class: 'detail', 'aria-live': 'polite' }, h('h3', {}, name), h('p', {}, a.description || 'No description available.'),
    h('p', { class: 'small' }, `Version ${k.version}, kernel interface ${k.abi}.` + (a.depends && a.depends.length ? ` Requires ${a.depends.join(', ')}.` : '')),
    k.abi !== b.img.abi && h('p', { class: 'warn' }, `Not compatible with this image, which uses kernel interface ${b.img.abi}.`),
    b.chosen.has(name) && mine.length > (inside ? 0 : 1) && h('label', { class: 'field' }, 'Version ', h('select', { onchange: e => set(e.target.value || null) },
      inside && h('option', { value: '', selected: !now }, `${was.version} (current)`),
      mine.map(f => h('option', { value: f.id, selected: f.id === now }, version(f) + (was && f.id === was.file ? ' (current)' : ''))))),
    h('p', { class: 'actions gap-s' }, b.chosen.has(name)
      ? button('Remove', () => { b.chosen.delete(name); render(); }, 'btn quiet')
      : button(was ? 'Restore' : 'Add', () => set(was ? was.file : mine[0].id), 'btn', { disabled: !was && !mine.length })));
}
/* The kexts of one image, what the chosen one is, and what changed. */
function editor(b) {
  const img = b.img;
  if (!img.can_change) return [h('h3', { class: 'gap-s' }, 'The kexts in this image cannot be changed'), h('p', {}, img.why_not)];
  const names = [...b.chosen.keys()].sort(), gone = img.kexts.map(k => k.name).filter(n => !b.chosen.has(n));
  const spare = [...new Set(kx.files.map(f => f.name))].filter(n => !b.chosen.has(n) && !original(b, n)).sort();
  const fresh = names.filter(n => !original(b, n)), other = img.kexts.filter(k => b.chosen.has(k.name) && b.chosen.get(k.name) !== k.file).map(k => k.name);
  return [h('div', { class: 'bricks' }, names.map(n => brick(b, n)), gone.map(n => brick(b, n, 'gone'))),
    spare.length > 0 && [h('p', { class: 'small' }, 'Available to add:'), h('div', { class: 'bricks out' }, spare.map(n => brick(b, n)))],
    h('p', { class: 'small' }, h('a', { href: '#library' }, 'Get more kexts in the Library')),
    detail(b),
    changed(b) && h('ul', { class: 'notes' }, gone.length > 0 && h('li', {}, 'Removed: ' + gone.join(', ')), fresh.length > 0 && h('li', {}, 'Added: ' + fresh.join(', ')),
      other.length > 0 && h('li', {}, 'Replaced: ' + other.join(', '))),
    warned(warnings(names, img.device))].flat().filter(Boolean);
}
const undo = b => button('Undo changes', () => { put(b.side, b.img, true); render(); }, 'btn quiet');

const onIt = sha => !!sha && (benches.phone.img ? benches.phone.img.sha256 === sha : !!kx.seen && kx.seen.sha256 === sha);
const inRam = i => !!i && (!i.partition || i.partition === 'boot');     // only those start from RAM
const inSlot = sha => !!sha && !!kx.seen && kx.seen.sha256 === sha;
function badge(i) {
  if (inSlot(i.sha256)) return h('span', { class: 'badge on' }, 'On the phone');
  if (onPhone && onPhone.state === 'ok' && onIt(i.sha256)) return h('span', { class: 'badge on' }, 'Booted from RAM');
  return (kx.seen || onPhone && onPhone.state === 'ok') && h('span', { class: 'badge' }, 'Not on the phone');
}
function computerPart() {
  const b = benches.pc;
  const open = path => act(async () => {
    if (changed(b) && !await ask('Discard changes?', 'The kext changes to this image are not saved.', 'Discard')) return;
    toWrite = '';
    await loadKexts(path, true);
  });
  const rows = [...kx.images], strange = b.img && !rows.some(i => i.path === b.img.path);
  if (strange) rows.unshift({ ...b.img, kexts: b.img.kexts.length });
  $('on-computer').replaceChildren(h('h2', {}, 'On this computer'),
    rows.length ? h('ul', { class: 'images' }, rows.map(i => h('li', {}, h('button', { type: 'button', 'aria-pressed': String(!!b.img && b.img.path === i.path), onclick: open(i.path), title: i.path },
      h('b', {}, stem(i.name)), h('span', { class: 'small' }, [i.device && i.device !== scan.device && modelOf(i.device), plural(i.kexts, 'kext'), i.date && when(i.date)].filter(Boolean).join(', ')), badge(i)))))
      : h('p', {}, 'No saved images. Read the image from your phone, or build a system first.'),
    h('p', { class: 'actions' }, scan.file_window && button('Open image', act(async () => { const r = await api('choose', { use: 'image', title: 'Choose a NamiOS boot image' }); if (r.path) await open(r.path)(); }), 'btn quiet'),
      button('Open folder', start('show-folder', { which: 'output' }), 'btn quiet')),
    ...(b.img ? [h('h3', { class: 'gap-s' }, stem(b.img.name)), ...editor(b)] : []),
    ...(changed(b) && b.img.can_change ? [nameField(b), h('p', { class: 'actions gap-s' }, button('Save as new image', act(async () => {
      const r = await api('kexts/save', { ...files(b), name: nameOf(b) });
      toWrite = '';
      await loadKexts(r.image.path, true);
    }), 'btn', { disabled: busy() }), undo(b))] : []));
}
function phonePart() {
  const b = benches.phone, s = onPhone && onPhone.state, running = s === 'ok', seen = kx.seen, img = b.img;
  const readIt = [h('p', { class: 'actions' }, button('Read from the phone', start('kexts/read-phone'), 'btn quiet', { disabled: !ready('twrp') })),
    !ready('twrp') && !busy() && h('p', { class: 'small' }, 'Requires TWRP.')];
  let text;
  if (running) text = `Running iOS ${onPhone.kernel.version || ''} with ${plural(onPhone.kexts.length, 'kext')}. `
    + (!img ? 'This image is not saved on this computer. To change kexts, read the boot image in TWRP.' : seen && !inSlot(img.sha256) ? 'Booted from RAM. Rebooting returns to the flashed image.' : '');
  else if (seen && img) text = `Flashed image, last checked ${when(seen.at)}.`;
  else if (seen) text = `The flashed image is not saved on this computer (last checked ${when(seen.at)}). Read it to see its kexts.`;
  else text = s === 'old' ? 'This NamiOS version does not report its kexts. Read the boot image in TWRP.' : 'Read the boot image in TWRP to see the installed kexts.';
  const asked = kx.trial && img && kx.trial.path === img.path && !changed(b);     // the question above saves it
  $('on-phone').replaceChildren(...[h('h2', {}, 'On the phone'), h('p', {}, text), ...readIt,
    ...(img ? [h('h3', { class: 'gap-s' }, stem(img.name)), ...editor(b)] : running ? [h('div', { class: 'bricks' }, onPhone.kexts.map(x => h('span', { class: kind(x.name) + (x.state && x.state !== 'loaded' ? ' gone' : '') }, x.name)))] : []),
    img && [!asked && nameField(b), h('p', { class: 'actions gap-s' },
      button('Boot from RAM', act(() => changed(b) ? api('kexts/try', { ...files(b), name: nameOf(b) }) : api('kexts/start', { image: img.path })), 'btn', { disabled: !ready(...STARTS) || !inRam(img) }),
      !asked && button('Save to this computer', act(async () => {
        const path = changed(b) ? (await api('kexts/save', { ...files(b), name: nameOf(b) })).image.path : (await api('kexts/copy', { image: img.path, name: nameOf(b) })).path;
        put('phone', b.img, true);
        toWrite = '';
        await loadKexts(path, true);
      }), 'btn quiet', { disabled: busy() }), changed(b) && undo(b)),
    h('p', { class: 'small gap-s' }, inRam(img) ? 'Booting from RAM does not change the phone. Rebooting returns to the flashed image.' : 'This image cannot be booted from RAM.')]].flat().filter(Boolean));
}
/* After a start from memory: does it work, and is it worth keeping? */
function trialPart() {
  const el = $('trial'), t = kx.trial;
  el.hidden = !t || (busy() && job && job.job_kind === 'ram-boot');
  if (el.hidden) return;
  if (trialInput.dataset.of !== t.path) { trialInput.dataset.of = t.path; trialInput.value = t.name; }
  el.replaceChildren(h('h2', {}, 'Did the phone boot correctly?'),
    h('p', {}, 'The changed image is running from RAM and is not saved. iOS takes one to two minutes to start.'),
    h('label', { class: 'field' }, 'Name ', trialInput),
    h('p', { class: 'actions gap-s' }, button('Yes, save image', act(async () => {
      const r = await api('kexts/trial', { keep: true, name: trialInput.value });
      toWrite = r.path;
      await loadKexts(r.path, !changed(benches.pc));
      $('write').scrollIntoView({ block: 'center' });
    }), 'btn', { disabled: busy() }), button('No, discard', act(async () => { await api('kexts/trial', { keep: false }); await loadKexts(); }), 'btn quiet', { disabled: busy() })));
}
const trialInput = h('input', { type: 'text', autocomplete: 'off', spellcheck: 'false', id: 'name-trial', maxlength: 100 });

/* Only saved images can be written. */
function writePart() {
  const pc = benches.pc, all = [...kx.images, ...(pc.img && !kx.images.some(i => i.path === pc.img.path) ? [pc.img] : []), ...kx.backups];
  const path = toWrite || (pc.img && pc.img.path) || (all[0] && all[0].path), it = all.find(i => i.path === path), m = mode();
  if (!it) return $('write').replaceChildren(h('h2', {}, 'Flash a saved image'), h('p', {}, 'No saved images.'));
  const names = it.names || it.kexts.map(k => k.name), notes = it.can_change === false ? [] : warnings(names, it.device);
  const wrong = device && device.known && it.device && device.product !== it.device;
  const writeIt = act(async () => {
    const yes = await ask('Flash this image?', [h('p', {}, h('b', {}, stem(it.name))), `This replaces the boot image in the active slot of the connected ${phoneModel()}. iOS and your data are not changed.`,
      ...(names.length ? notes : []), m === 'twrp' ? 'The current boot image is backed up to this computer first.' : 'The current boot image cannot be backed up in fastboot. Use TWRP to back it up.',
      ...(inRam(it) ? ['If you have not tested this image, boot it from RAM first.'] : [])], 'Flash', { danger: true });
    if (yes) await api('kexts/start', { image: path, write: true, confirmed: true });
  });
  const options = list => list.map(i => h('option', { value: i.path, selected: i.path === path }, stem(i.name) + (inSlot(i.sha256) ? ' (on the phone)' : '')));
  $('write').replaceChildren(...[h('h2', {}, 'Flash a saved image'),
    h('label', { class: 'field' }, 'Saved image ', h('select', { onchange: e => { toWrite = e.target.value; render(); } }, options(all.filter(i => !kx.backups.includes(i))),
      kx.backups.length > 0 && h('optgroup', { label: 'Backups from the phone' }, options(kx.backups)))),
    inSlot(it.sha256) && h('p', { class: 'gap-s' }, 'This image is already on the phone.'),
    changed(pc) && pc.img.path === path && h('p', { class: 'warn gap-s' }, 'Unsaved changes are not included.'),
    wrong && h('p', { class: 'warn gap-s' }, `This image is for the ${(kx.phones[it.device] || {}).model || it.device}, not the connected phone.`),
    names.length > 0 && !(pc.img && pc.img.path === path) && warned(notes),       // for that one it stands above already
    h('p', { class: 'actions gap-s' }, button('Boot from RAM', start('kexts/start', { image: path }), 'btn', { disabled: !ready(...STARTS) || wrong || !inRam(it) }),
      button('Flash', writeIt, 'btn quiet', { disabled: !ready('fastboot', 'twrp') || wrong })),
    !busy() && !ready('fastboot', 'twrp') && h('p', { class: 'small gap-s' }, m === 'none' ? 'No phone connected.' : 'Flashing requires fastboot or TWRP.'),
    !inRam(it) && h('p', { class: 'small gap-s' }, 'This image cannot be booted from RAM.')].filter(Boolean));
}
function kextsPage() {
  if (!kx || !scan) return;
  phoneBar($('phone-bar')); trialPart(); computerPart(); phonePart(); writePart();
}
/* ---- Library ---- */
let lib = null, checking = false, show = 'phone';        // show: phone | here | updates | all
const loadLibrary = act(async (check = false) => {
  checking = check; render();
  try { lib = await api('library' + (check ? '?check=1' : '')); } finally { checking = false; }
  render();
});
const STATE = { current: 'Downloaded', update: 'Update available', local: 'Not from a release', available: 'Not downloaded', unavailable: 'Not in the latest release' };
const stateOf = k => lib.error && k.state === 'local' ? 'Downloaded' : lib.error && k.state === 'unavailable' ? 'Not downloaded' : STATE[k.state];
const getKexts = names => start('kexts/get', { device: scan.device, names });
const get = k => button(k.state === 'update' ? 'Update' : 'Download', k.community ? start('kexts/get', { community: k.name }) : getKexts([k.name]), k.state === 'update' ? 'btn' : 'btn quiet',
  { disabled: busy(), 'aria-label': `${k.state === 'update' ? 'Update' : 'Download'} ${k.name}` });
const short = code => modelOf(code).replace(/^Google /, '');
function platforms(k) {
  if (k.any) return 'All phones';
  if (!k.phones.length) return 'Unknown';
  const chips = [...new Set(k.phones.map(c => (kx.phones[c] || {}).chip).filter(Boolean))];
  return `${k.phones.map(short).join(', ')}${chips.length ? ` (${chips.join(', ')})` : ''}`;
}
function kextRow(k) {
  const now = k.files[0] || k.latest, removable = k.files.filter(f => f.removable);
  const fact = (name, value) => h('div', {}, h('dt', {}, name), h('dd', {}, value));
  return h('li', {}, h('div', {},
    h('h3', { class: 'kext-name' }, h('span', { class: 'chip ' + (['base', 'soc', 'periph', 'data'].includes(k.kind) ? 'k-' + k.kind : 'k-other') }), k.name),
    h('p', {}, k.description || 'No description available.'),
    h('dl', { class: 'kext-facts' }, fact('Version', now ? now.version : '–'), fact('KPI version', now ? String(now.abi ?? '–') : '–'),
      fact('Requires', k.depends ? k.depends.join(', ') || 'None' : 'Not stated'), fact('Tested on', k.tested.map(short).join(', ') || 'None'), fact('Supported phones', platforms(k))),
    k.community && h('p', { class: 'small' }, `By ${k.community.author}. ${k.community.license}.` + (k.community.replaces ? ` Replaces ${k.community.replaces}. ` : ' '), link(k.community.source, 'Source code')),
    k.files.length > 0 && h('details', { 'data-key': k.name }, h('summary', {}, plural(k.files.length, 'file')), h('ul', { class: 'copies' }, k.files.map(f => h('li', {},
      h('code', { title: f.path }, base(f.path)), ` ${f.version}, KPI ${f.abi}, ${size(f.size)}${f.tag ? `, release ${f.tag}` : ''} `,
      f.removable && button('Delete', act(async () => {
        if (!await ask(`Delete ${f.name}?`, `${base(f.path)} is removed from the library. Saved images are not changed.`, 'Delete')) return;
        await api('kexts/delete', { id: f.id });
        await Promise.all([loadKexts(), loadLibrary()]);
      }), 'linkish', { disabled: busy(), 'aria-label': 'Delete ' + base(f.path) })))))),
  h('div', { class: 'actions' }, h('span', { class: 'lib-state s-' + k.state }, stateOf(k)), k.latest && k.state !== 'current' && get(k)));
}
function libraryPage() {
  if (!scan || !kx) return;
  $('library-model').replaceChildren(...modelField());
  const wait = lib ? '' : 'Loading…', all = lib ? lib.kexts : [], mine = k => k.any || k.phones.includes(scan.device) || !k.phones.length && k.files.length > 0, own = all.filter(k => !k.community);
  const updates = own.filter(k => k.state === 'update'), missing = own.filter(k => mine(k) && k.state === 'available');
  const n = lib && lib.kernel, latest = n && n.latest;
  $('updates').replaceChildren(...[h('h2', {}, 'Updates'), wait && h('p', {}, wait),
    n && h('dl', { class: 'facts' }, h('dt', {}, 'Base kernel'), h('dd', {}, n.have ? `Downloaded: ${n.have}. ` : 'Not downloaded. ', latest ? n.have === latest.tag ? 'Up to date.' : `Latest: ${latest.tag} (${latest.date}, KPI version ${latest.abi}).` : ''),
      h('dt', {}, 'Kexts'), h('dd', {}, updates.length ? `${plural(updates.length, 'update')} available: ${updates.map(k => k.name).join(', ')}` : lib.error ? 'Unknown' : 'Up to date.')),
    lib && lib.error && h('p', { class: 'warn' }, `Could not check for updates. ${lib.error}`),
    lib && h('p', { class: 'actions gap-s' }, button(checking ? 'Checking' : 'Check for updates', () => loadLibrary(true), 'btn', { disabled: busy() || checking }),
      latest && n.have !== latest.tag && button(`Download kernel ${latest.tag}`, start('release/get'), 'btn quiet', { disabled: busy() }),
      updates.length > 0 && button('Update all kexts', getKexts(updates.map(k => k.name)), 'btn quiet', { disabled: busy() })),
    lib && h('p', { class: 'small' }, [lib.checked && `Last checked ${when(lib.checked)}.`, 'A new base kernel is used the next time you build.'].filter(Boolean).join(' '))].filter(Boolean));
  const views = [['phone', `For the ${scan.device_model}`, mine], ['here', 'Downloaded', k => k.files.length], ['updates', 'Updates', k => k.state === 'update'], ['all', 'All kexts', () => true]];
  const rows = own.filter((views.find(v => v[0] === show) || views[0])[2]).sort((a, b) => !!b.files.length - !!a.files.length);     // downloaded ones first
  $('library').replaceChildren(...[h('h2', {}, 'Kexts'), h('p', {}, 'Downloaded kexts can be added to an image under Kexts.'),
    h('p', { class: 'actions' }, button('Get the kexts for my phone', start('kexts/get', { device: scan.device }), 'btn', { disabled: busy() || !!lib && !missing.length && !updates.some(mine) }),
      button('Add kext files', act(async () => { if (!scan.file_window) return browse(); await added((await api('choose', { use: 'kexts', title: 'Choose kexts or a kext pack' })).added); }), 'btn quiet', { disabled: busy() }),
      button('Show in file browser', start('show-folder', { which: 'kexts' }), 'btn quiet'),
      h('a', { class: 'btn quiet', href: REPO, target: '_blank', rel: 'noopener' }, 'Browse for kexts')),
    gotKexts && gotKexts.device === scan.device && gotKexts.not_there.length > 0 && h('p', { class: 'warn gap-s' }, `Not in release ${gotKexts.tag}: ${gotKexts.not_there.join(', ')}.`),
    lib && h('label', { class: 'field gap-s' }, 'Show ', h('select', { onchange: e => { show = e.target.value; render(); } }, views.map(([v, t, f]) => h('option', { value: v, selected: v === show }, `${t} (${own.filter(f).length})`)))),
    wait ? h('p', {}, wait) : rows.length ? h('ul', { class: 'files kexts' }, rows.map(kextRow)) : h('p', { class: 'gap-s' }, 'No kexts.')].filter(Boolean));
  const others = all.filter(k => k.community);
  $('community').replaceChildren(wait ? h('p', {}, wait) : others.length ? h('ul', { class: 'files kexts' }, others.map(kextRow)) : h('p', {}, 'None available.'));
}

/* ---- Help ---- */
function helpPage() {
  if (!scan) return;
  $('report').disabled = busy();
  $('folders').replaceChildren(...[['Input files', scan.paths.inputs_dir, 'inputs'], ['Output files', scan.paths.output_dir, 'output'], ['Temporary files', scan.paths.work_dir]].map(([t, p, which]) =>
    h('div', {}, h('dt', {}, t), h('dd', {}, h('code', {}, p), which && [' ', button('Open', start('show-folder', { which }), 'linkish', { 'aria-label': 'Open folder: ' + t })]))));
  const have = device && device.adb_available && device.fastboot_available;
  $('tools').replaceChildren(h('p', {}, have ? 'Installed.' : 'Required to connect to the phone.'), ...(have || !device ? [] : [getTools()]));
  const r = job && job.job_kind === 'report' && job.result;
  $('report-result').replaceChildren(...(r ? [h('h3', { class: 'gap' }, r.verdict), h('ul', {}, (r.advice || []).map(a => h('li', {}, a))),
    h('p', {}, 'Saved as ', h('code', {}, r.report), '. Review it before attaching it to a GitHub issue.')] : []));
}

/* ---- everything ---- */
function render() {
  page = ['library', 'kexts', 'help'].includes(location.hash.slice(1)) ? location.hash.slice(1) : 'install';
  for (const p of ['install', 'library', 'kexts', 'help']) $('page-' + p).hidden = p !== page;
  for (const a of document.querySelectorAll('.nav a')) a.toggleAttribute('aria-current', a.hash.slice(1) === page);
  sea();
  const open = [...document.querySelectorAll('details[data-key][open]')].map(d => d.dataset.key);
  // Rebuilding the page must not take the keyboard focus away from a button that is still there
  const at = document.activeElement, caret = at && at.type === 'text' && [at.selectionStart, at.selectionEnd], key = at && at !== document.body && !at.id ? [at.tagName, at.textContent, at.getAttribute('aria-label')].join('|') : '';
  ({ install: installPage, library: libraryPage, kexts: kextsPage, help: helpPage })[page]();
  for (const d of document.querySelectorAll('details[data-key]')) d.open = open.includes(d.dataset.key);
  if (key && !document.body.contains(at)) for (const b of document.querySelectorAll('button, select')) if ([b.tagName, b.textContent, b.getAttribute('aria-label')].join('|') === key) { b.focus(); break; }
  if (caret && document.activeElement !== at && document.body.contains(at)) { at.focus({ preventScroll: true }); at.setSelectionRange(...caret); }
  if (key && document.activeElement === document.body && page === 'kexts') { const b = document.querySelector('.bricks [aria-pressed=true]'); if (b) b.focus(); }
}
function take(newScan) { scan = newScan; $('footer').textContent = `Version ${scan.installer_version}. Apple, Google and Qualcomm files are not included. No data is collected.`; render(); }

async function askDevice() {
  if (document.hidden || busy()) return;
  const before = JSON.stringify([device, onPhone]), there = () => JSON.stringify([device && device.phone, device && device.boot_sha256, onPhone && onPhone.image]), was = there();
  try {
    device = await api('device');
    onPhone = device.connected ? { state: 'none', usb: false } : await api('phone');
    if (kx && there() !== was) return await loadKexts();
  } catch { return; }
  if (JSON.stringify([device, onPhone]) !== before) render();
}
async function openPage() {
  render();
  if (page !== 'kexts' && page !== 'library') return;
  if (!kx) await loadKexts();
  askDevice();
  if (page === 'library') return loadLibrary();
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
async function copyIn(list, asInput = false) {
  const total = list.reduce((n, [, f]) => n + f.size, 0) || 1, toKexts = ['library', 'kexts'].includes(page) && !asInput, got = [];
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
  if (job.stage === 'done' && job.job_kind === 'get-kexts') { if (job.result.model) gotKexts = job.result; return added(job.result.added); }
  if (job.stage === 'done' && job.job_kind === 'device-pack') { other = ''; return selectPhone(job.result.device); }
  if (page === 'library') return loadLibrary();
  if (kx && ['build', 'read-phone', 'write-boot', 'ram-boot'].includes(job.job_kind)) return loadKexts();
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
    if (!document.activeElement || !document.activeElement.matches('input, select')) $('headline').focus({ preventScroll: true });      // not while someone types
    await finished();
  });
  events.onerror = () => { $('headline').textContent = 'The installer is not running'; $('subline').textContent = 'Restart the program.'; };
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
