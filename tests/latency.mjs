// SPDX-License-Identifier: GPL-2.0-only
// Round-trip times to an FTP server on the console: node tests/latency.mjs <address> [user] [password] [port]
//   handshake  one TCP connection at a time: the console's network stack alone
//   syn burst  4 connections at once, time to the last answer: grouping of received packets
//   paced      a command every 16.7 ms, like a game: also the FTP server
//   burst      4 commands in separate packets, time to the last reply: packets held back in sending
// Run it before and after a change, and to another PC for the share of this PC. A Wi-Fi or
// virtual machine network can be worse than what is measured here.
import net from 'net';
const [,, ip, user = 'xbox', pass = 'xbox', port = '21'] = process.argv;
if (!ip) { console.log('usage: node tests/latency.mjs <address> [user] [password] [port]'); process.exit(1); }
const ms = () => Number(process.hrtime.bigint()) / 1e6;
const wait = t => new Promise(r => setTimeout(r, t));
const show = (name, a) => {
    a.sort((x, y) => x - y);
    const q = p => a[Math.floor((a.length - 1) * p)].toFixed(2).padStart(6);
    console.log(`${name.padEnd(10)} n=${String(a.length).padEnd(4)} min ${q(0)}  median ${q(.5)}  90% ${q(.9)}  99% ${q(.99)}  max ${q(1)} ms`);
};
const open = () => new Promise((ok, no) => {
    const t = ms(), s = net.connect({ host: ip, port: +port, noDelay: true }, () => ok([s, ms() - t]));
    s.on('error', no);
});

const one = [], four = [];
for (let i = 0; i < 100; i++) {
    const [s, t] = await open();
    one.push(t);
    s.destroy();
    await wait(30 + i % 7);
}
show('handshake', one);
for (let i = 0; i < 50; i++) {
    const c = await Promise.all([open(), open(), open(), open()]);
    four.push(Math.max(...c.map(x => x[1])));
    c.forEach(x => x[0].destroy());
    await wait(100 + i % 7);
}
show('syn burst', four);

const [s] = await open();
let text = '', want = 0, done = () => {};
s.on('data', d => {
    text += d;
    for (let n; (n = text.indexOf('\n')) >= 0; text = text.slice(n + 1))
        if (/^\d{3} /.test(text) && --want === 0) done(ms());     // the last line of a reply
});
s.on('close', () => { if (want > 0) { console.log('connection closed'); process.exit(1); } });
const replies = n => new Promise(r => { want = n; done = r; });
const ask = async (c, n = 1) => {
    const r = replies(n), t = ms();
    for (let i = 0; i < n; i++) s.write(c + '\r\n');            // noDelay: one packet each
    return await r - t;
};
await replies(1);
await ask('USER ' + user);
await ask('PASS ' + pass);
const paced = [], burst = [];
for (let i = 0, next = ms(); i < 1200; i++, next += 1000 / 60) {
    await wait(Math.max(0, next - ms()));
    paced.push(await ask('NOOP'));
}
show('paced', paced);
for (let i = 0; i < 200; i++) { burst.push(await ask('NOOP', 4)); await wait(20 + i % 7); }
show('burst', burst);
want = 0;
s.end('QUIT\r\n');
