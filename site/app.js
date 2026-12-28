/* Fills the pages from the data that tools/build-site.py puts into them. Text always goes in as text, never as markup. */
'use strict';
{
const D = JSON.parse(document.getElementById('data').textContent);
const $ = id => document.getElementById(id);
const DOCS = D.repo + '/blob/main/';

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
const size = n => n >= 1e6 ? (n / 1e6).toFixed(1) + ' MB' : Math.max(1, Math.round(n / 1e3)) + ' kB';
const day = iso => new Date(iso + 'T12:00:00Z').toLocaleDateString('en-GB', { day: 'numeric', month: 'long', year: 'numeric', timeZone: 'UTC' });
const kind = name => D.kexts[name].category.split('/')[0];
const link = (href, text) => h('a', { href }, text);
const model = code => (D.devices.find(d => d.codename === code) || { model: code }).model.replace('Google ', '');
const fits = (kext, code) => kext.devices.includes(code) || kext.devices.includes('any');

function hash(sha) {
  return sha ? h('details', { class: 'sha' }, h('summary', {}, 'SHA-256'), h('code', {}, sha)) : null;
}

/* ---- About ---- */
function about() {
  const phone = D.devices[0];
  $('bricks').append(...phone.kexts.map(n => h('span', { class: 'k-' + kind(n) }, n)));
  $('as-of').textContent = 'As of ' + D.status.as_of + '.';
  $('works').append(...D.status.works.map(([name, text]) => h('div', {}, h('dt', {}, name), h('dd', {}, text))));
  $('partly').append(...D.status.partly.map(([name, works, missing]) => h('div', {}, h('dt', {}, name),
    h('dd', {}, h('b', {}, 'Works: '), works), h('dd', {}, h('b', {}, 'Missing: '), missing))));
}

/* ---- Download ---- */
function fileRow(file, title, text) {
  return file && h('li', {}, h('div', {}, h('h3', {}, title), h('p', {}, text), hash(file.sha256)),
    h('a', { class: 'btn', href: file.url, 'aria-label': 'Download ' + title }, 'Download', h('small', {}, size(file.size))));
}

const SYSTEMS = {
  'windows-x64': ['Windows 10 or 11', 'If Windows shows a warning, select "More info", then "Run anyway".'],
  'macos-arm64': ['Mac with an Apple chip', 'Open the ZIP, then the program. If macOS blocks it, go to System Settings, Privacy & Security, and choose "Open Anyway".'],
  'macos-x64': ['Mac with an Intel chip', 'Open the ZIP, then the program. If macOS blocks it, go to System Settings, Privacy & Security, and choose "Open Anyway".'],
  'linux-x64': ['Linux', 'Allow the file to run (in its properties, or with chmod +x), then open it.'],
};
function here() {     // which of them this computer can use; a browser does not tell the two kinds of Mac apart
  const ua = navigator.userAgent;
  return /Android|iPhone|iPad/.test(ua) ? '' : /Windows/.test(ua) ? 'windows' : /Mac/.test(ua) ? 'macos' : /Linux/.test(ua) ? 'linux' : '';
}
function installer() {
  const i = D.installer;
  if (!i) return h('p', {}, 'The installer has not been released yet. You can ', link(DOCS + 'installer/README.md', 'run it from the source code'), '.');
  const mine = here(), all = Object.keys(SYSTEMS).filter(s => i.files[s]);
  const rows = names => h('ul', { class: 'files' }, names.map(s => fileRow(i.files[s], SYSTEMS[s][0], SYSTEMS[s][1])));
  const first = all.filter(s => mine && s.startsWith(mine)), rest = all.filter(s => !first.includes(s));
  return [first.length ? rows(first) : null, first.length && rest.length ? h('details', {}, h('summary', {}, 'Other systems'), rows(rest)) : rows(rest),
    h('p', { class: 'small' }, 'From ', link(i.url, i.tag), '. The program is not signed, which is why your system asks before the first start. It is built in public from the source on GitHub.')];
}

function released(d) {
  const r = d.release, f = r.files;
  const community = D.community.filter(k => fits(k, d.codename));
  return [
    h('section', { class: 'band' },
      h('h2', {}, 'Installer'),
      h('p', {}, 'Downloads the kernel and kexts for your phone, builds the system from your iOS files and installs it. It also manages kexts.'),
      installer()),
    h('section', { class: 'band tint' },
      h('h2', {}, 'Requirements'),
      h('ul', { class: 'needs' },
        h('li', {}, h('b', {}, 'An unlocked bootloader. '), 'Unlocking and installing both erase the phone. Back it up first.'),
        h('li', {}, h('b', {}, 'iOS 27.3 (24C69) for the iPhone 11 Pro. '), 'The official IPSW, about 11 GB. ', link('https://ipsw.me/download/iPhone12,3/24C69/', 'Find it on ipsw.me')),
        h('li', {}, h('b', {}, 'Your phone\'s stock firmware. '), 'Google\'s factory image. ', link('https://developers.google.com/android/images#' + d.codename, 'Google\'s download page')),
        h('li', {}, h('b', {}, 'A computer with 55 GB of free space, '), 'and a USB cable. On Windows the phone may also need ', link('https://developer.android.com/studio/run/win-usb', 'Google\'s USB driver'), '.')),
      h('p', {}, 'The boot image can be tested from RAM before installing. ', link(DOCS + 'installer/README.md', 'Installer guide'))),
    h('section', { class: 'band' },
      h('h2', {}, 'Kernel and kexts: ' + r.tag),
      h('p', {}, day(r.date), r.prerelease ? ', test release. ' : '. ', link(r.url, 'Release notes')),
      h('p', {}, 'The installer downloads these files automatically. Use them for a manual installation.'),
      h('ul', { class: 'files' },
        fileRow(f.oss, 'Kernel and system pack', 'The kernel, boot shim, Metal driver and phone tools' + (r.kexts_in_oss ? ', with the kexts for this phone.' : '.')),
        fileRow(f.kexts, 'Kexts for the ' + d.model, (r.kexts.length ? r.kexts.length + ' drivers' : 'The drivers') + ' that fit the kernel from this release.')),
      f.kernel && h('p', { class: 'small' }, 'Kernel only: ', link(f.kernel.url, f.kernel.name), ' (' + size(f.kernel.size) + '). Included in the pack above.')),
    community.length ? h('section', { class: 'band tint' }, h('h2', {}, 'Community kexts for this phone'), communityList(community)) : null,
    r.kexts.length ? h('section', { class: 'band' }, h('h2', {}, 'Kext pack contents'),
      h('div', { class: 'scroll' }, h('table', {}, h('thead', {}, h('tr', {}, ['Kext', 'Version', 'Size', 'Hardware'].map(t => h('th', {}, t)))),
        h('tbody', {}, r.kexts.map(k => h('tr', {}, h('td', { class: 'name' }, k.name), h('td', {}, k.version), h('td', { class: 'num' }, size(k.size)),
          h('td', {}, (D.kexts[k.name] || {}).description || ''))))))) : null,
  ];
}

function unreleased(d) {
  const verified = d.status === 'verified';
  return [h('section', { class: 'band' },
    h('h2', {}, 'No download available'),
    h('p', {}, verified ? 'There is no release with kexts for this phone. You can build them from source.'
      : `NamiOS has not been booted on the ${d.model}. The repository has its device data and ${d.kexts.length} of its drivers, but `
        + (d.missing.length ? `the ${d.missing.join(' and ')} ${d.missing.length > 1 ? 'drivers are' : 'driver is'} missing.` : 'they are untested.')),
    h('p', {}, 'To help, boot the test image on this phone. It runs from RAM and needs no Apple files.'),
    h('p', { class: 'actions' }, h('a', { class: 'btn', href: DOCS + 'docs/porting-to-your-device.md' }, 'Read the porting guide'),
      h('a', { class: 'btn quiet', href: 'kexts.html#' + d.codename }, 'View kexts')))];
}

function download() {
  const buttons = D.devices.map(d => h('button', { type: 'button', 'data-code': d.codename, onclick: () => { history.replaceState(null, '', '#' + d.codename); show(); } },
    h('b', {}, d.model), h('span', {}, `${d.chip}, ${d.codename}`), h('span', { class: 'state ' + d.status }, d.status === 'verified' ? 'Runs NamiOS' : 'Untested')));
  const show = () => {
    const d = D.devices.find(x => x.codename === location.hash.slice(1));
    for (const b of buttons) b.setAttribute('aria-pressed', String(!!d && b.dataset.code === d.codename));
    $('phone').replaceChildren(...(d ? (d.release ? released(d) : unreleased(d)).filter(Boolean) : [
      h('section', { class: 'band' }, h('p', {}, 'For other Snapdragon phones, a starter device folder can be generated from the phone\'s device tree. ',
        link(DOCS + 'docs/porting-to-your-device.md', 'Porting guide')))]));
  };
  $('phones').append(...buttons);
  addEventListener('hashchange', show);
  show();
}

/* ---- Kexts ---- */
function communityList(list) {
  const abi = Math.max(...Object.values(D.kexts).map(k => k.abi));
  return h('ul', { class: 'files' }, list.map(k => h('li', {}, h('div', {},
    h('h3', {}, k.name + ' ' + k.version),
    h('p', {}, k.description),
    h('p', { class: 'small' }, `By ${k.author}. ${k.license}. For: ${k.devices.map(c => c === 'any' ? 'any phone' : model(c)).join(', ')}. Tested: ${k.verification}`
      + (k.tested_on.length ? ` on ${k.tested_on.map(model).join(', ')}.` : '.') + (k.replaces ? ` Replaces ${k.replaces}.` : '')),
    k.kpi_abi_version !== abi && h('p', { class: 'warn' }, `Made for kernel interface ${k.kpi_abi_version}; the current one is ${abi}. Not compatible.`),
    h('p', { class: 'small' }, link(k.source, 'Source code')), hash(k.download.sha256)),
  h('a', { class: 'btn', href: k.download.url, rel: 'noopener', 'aria-label': 'Download ' + k.name }, 'Download', h('small', {}, size(k.download.size_bytes))))));
}

function kexts() {
  const groups = [['base', 'All phones'], ['soc', 'Snapdragon'], ['periph', 'Board components'], ['data', 'Chipset profiles']];
  const select = $('for');
  select.append(h('option', { value: '' }, 'all phones'), ...D.devices.map(d => h('option', { value: d.codename }, d.model)));
  const show = () => {
    const d = D.devices.find(x => x.codename === location.hash.slice(1));
    select.value = d ? d.codename : '';
    const names = Object.keys(D.kexts).filter(n => !d || d.kexts.includes(n));
    $('official').replaceChildren(...groups.flatMap(([id, title]) => {
      const mine = names.filter(n => kind(n) === id);
      return mine.length ? [h('h2', {}, title), h('dl', { class: 'kexts k-' + id }, mine.map(n => {
        const users = D.devices.filter(x => x.kexts.includes(n)), k = D.kexts[n];
        return h('div', {}, h('dt', {}, n), h('dd', {}, k.description),
          h('dd', { class: 'small' }, users.length === D.devices.length ? 'Every phone in the list' : users.map(x => model(x.codename)).join(', '),
            k.depends.length ? '. Needs ' + k.depends.join(', ') : ''));
      }))] : [];
    }), ...(d && d.missing.length ? [h('p', { class: 'warn' }, `Missing for this phone: ${d.missing.join(' and ')}.`)] : []));
    const list = D.community.filter(k => !d || fits(k, d.codename));
    $('community-list').replaceChildren(list.length ? communityList(list)
      : h('p', { class: 'empty' }, D.community.length ? 'None available for this phone.' : 'None available.'));
  };
  select.addEventListener('change', () => { history.replaceState(null, '', select.value ? '#' + select.value : location.pathname); show(); });
  addEventListener('hashchange', show);
  show();
}

if ($('bricks')) about();
if ($('phones')) download();
if ($('official')) kexts();
for (const el of document.querySelectorAll('.built')) el.textContent = 'Page updated ' + day(D.built) + '.';
}
