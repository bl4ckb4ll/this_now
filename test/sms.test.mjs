import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import { createHash, createHmac } from 'node:crypto';
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { test } from 'node:test';

const binary = fileURLToPath(new URL('../this_now', import.meta.url));
const catalog = fileURLToPath(new URL('../catalog', import.meta.url));
const account = 'AC' + 'a'.repeat(32);
const service = 'MG' + 'b'.repeat(32);
const token = 'fixture-only';
const url = 'https://example.invalid/sms';
const simulated = '+12025550101';
const webhookFixture = '+12025550102';
const secondSimulated = '+12025550103';
const frost = 'nothing-gold-can-stay';

function setup(context) {
    const state = mkdtempSync(join(tmpdir(), 'this-now-'));
    context.after(() => rmSync(state, { recursive: true, force: true }));
    const run = (args, extra = {}, input) => {
        const result = spawnSync(binary, args, {
            encoding: 'utf8',
            env: {
                THIS_NOW_CATALOG: catalog,
                THIS_NOW_STATE: state,
                THIS_NOW_WEBHOOK_URL: url,
                THIS_NOW_LIVE_ENABLED: 'no',
                TWILIO_ACCOUNT_SID: account,
                TWILIO_MESSAGING_SERVICE_SID: service,
                TWILIO_AUTH_TOKEN: token,
                ...extra,
            },
            input,
        });
        assert.ifError(result.error);
        return result;
    };
    const inbound = (body, event, overrides = {}, signatureOverride) => {
        const params = {
            Body: body,
            From: webhookFixture,
            To: '+12025550199',
            NumMedia: '0',
            AccountSid: account,
            MessagingServiceSid: service,
            MessageSid: 'SM' + event.padStart(32, '0'),
            ...overrides,
        };
        const input = new URLSearchParams(params).toString();
        const signingInput = Object.keys(params).sort().reduce(
            (data, field) => data + field + params[field], url,
        );
        const signature = createHmac('sha1', token).update(signingInput).digest('base64');
        return run([], {
            GATEWAY_INTERFACE: 'CGI/1.1',
            REQUEST_METHOD: 'POST',
            CONTENT_TYPE: 'application/x-www-form-urlencoded',
            CONTENT_LENGTH: String(Buffer.byteLength(input)),
            HTTP_X_TWILIO_SIGNATURE: signatureOverride ?? signature,
        }, input);
    };
    const active = (phone, event, body = 'START') =>
        run(['simulate-inbound', phone, event, body]);
    const preview = (occasion, phone, poem = frost) =>
        run(['simulate-preview', occasion, phone, poem]);
    const save = (contents, name = 'preview.sms') => {
        const path = join(state, name);
        writeFileSync(path, contents);
        return [path, createHash('sha256').update(contents).digest('hex')];
    };
    return { run, inbound, active, preview, save, state };
}

test('the catalog renders full text, published links and the Frost pairing', (context) => {
    const { run } = setup(context);
    const full = run(['render', frost]);
    const verse = readFileSync(join(catalog, frost + '.txt'), 'utf8');
    assert.equal(full.status, 0);
    assert.ok(full.stdout.startsWith('Nothing Gold Can Stay\nRobert Frost\n\n' + verse + '\n'));
    assert.match(full.stdout, /New Hampshire \(1923\)\nhttps:\/\/www\.poetryfoundation\.org\//);
    assert.match(full.stdout, /Reply STOP to unsubscribe\.\n$/);
    const link = run(['render', 'duet']);
    assert.equal(link.status, 0);
    assert.match(link.stdout,
        /^Duet\nEmmett Williams\n\nisomorphismes Tumblr\nhttps:\/\/isomorphismes\.tumblr\.com\//);
    assert.match(readFileSync(join(catalog, 'poems.tsv'), 'utf8'),
        /^death-of-the-hired-man\t[^\n]+\ttwo-tramps-in-mud-time$/m);
});

test('short verse preserves stanza breaks and long verse becomes link-only', (context) => {
    const { run, state } = setup(context);
    writeFileSync(join(state, 'poems.tsv'),
        'id\ttitle\tpoet\tattribution\turl\ttext\tfollow_with\n' +
        'sample\tSample\tTest Poet\tTest edition\thttps://example.invalid/read\tsample\t-\n');
    const lines = 'First line\n  Indented line\n\nSecond stanza\n';
    writeFileSync(join(state, 'sample.txt'), lines);
    const rendered = () => run(['render', 'sample'], { THIS_NOW_CATALOG: state });
    assert.ok(rendered().stdout.includes(lines + '\nTest edition\n'));
    writeFileSync(join(state, 'sample.txt'), lines.repeat(30));
    const link = rendered();
    assert.equal(link.status, 0);
    assert.match(link.stdout, /^Sample\nTest Poet\n\nTest edition\nhttps:\/\/example\.invalid\/read\n/);
    assert.ok(!link.stdout.includes('First line'));
});

test('simulation requires opt-in, exact approval and an unused occasion', (context) => {
    const { run, active, preview, save, state } = setup(context);
    assert.equal(preview('november', simulated).status, 1);
    assert.equal(active(simulated, 'one', ' start ').stdout, 'subscribed\n');
    const result = preview('november', simulated);
    assert.equal(result.status, 0);
    assert.equal(preview('november', secondSimulated).status, 1);
    const [path, digest] = save(result.stdout);
    assert.equal(run(['simulate-send', path, '0'.repeat(64)]).status, 1);
    const delivered = run(['simulate-send', path, digest]);
    assert.equal(delivered.status, 0);
    assert.equal(delivered.stdout, 'SIMULATED ' + simulated + '\n' +
        result.stdout.split('\n').slice(3).join('\n'));
    assert.match(readFileSync(join(state, 'send-sim-november-' + simulated), 'utf8'),
        /\tsimulated\n$/);
    assert.match(run(['simulate-send', path, digest]).stderr, /already have a send record/);
    assert.match(run(['send-approved', path, digest]).stderr, /invalid approved SMS preview/);
});

test('STOP invalidates a previously approved message and START replay cannot resubscribe', (context) => {
    const { run, active, preview, save } = setup(context);
    active(simulated, 'start-one');
    const [path, digest] = save(preview('november', simulated).stdout);
    assert.equal(active(simulated, 'stop-one', 'uNsUbScRiBe').stdout, 'unsubscribed\n');
    assert.equal(active(simulated, 'start-one').stdout, 'unsubscribed\n');
    assert.match(run(['simulate-send', path, digest]).stderr, /no current subscription/);
    assert.equal(preview('november', simulated).status, 1);
    assert.equal(active(simulated, 'start-two').stdout, 'subscribed\n');
    assert.equal(preview('november', simulated).status, 0);
});

test('signed Twilio fixture records STOP, rejects forgery and preserves replay protection', (context) => {
    const { inbound, active, preview, state } = setup(context);
    const record = join(state, 'sms-' + webhookFixture);
    assert.match(inbound('START', '1', {}, 'A'.repeat(28)).stdout, /403 Forbidden/);
    assert.match(inbound('START', '1', { MessagingServiceSid: 'MG' + 'c'.repeat(32) }).stdout,
        /400 Bad Request/);
    assert.equal(existsSync(record), false);
    assert.match(inbound('START', '1').stdout, /200 OK[\s\S]*<Response\/>/);
    assert.match(inbound('CANCEL', '2', { OptOutType: 'STOP' }).stdout, /200 OK/);
    assert.match(inbound('START', '1').stdout, /200 OK/);
    assert.deepEqual(readFileSync(record, 'utf8').trimEnd().split('\n')
        .map(line => line.split('\t').at(-1)), ['START', 'STOP']);
    assert.equal(preview('november', webhookFixture).status, 1);
    assert.equal(active(webhookFixture, 'sim-one').status, 0);
    assert.equal(preview('november', webhookFixture).status, 0);
    assert.match(readFileSync(record, 'utf8'), /\tSTOP\n$/);
});

test('the real delivery command stays disabled despite a signed opt-in and approval digest', (context) => {
    const { run, inbound, save } = setup(context);
    // This is a fictional fixture outside the simulator's reserved subrange.
    const number = '+12125550100';
    assert.match(inbound('START', '1', { From: number }).stdout, /200 OK/);
    const preview = run(['preview', 'november', number, frost]);
    assert.equal(preview.status, 0);
    const [path, digest] = save(preview.stdout);
    assert.match(run(['send-approved', path, digest]).stderr, /live SMS is disabled/);
    assert.match(inbound('STOP', '2', { From: number, OptOutType: 'STOP' }).stdout, /200 OK/);
    assert.match(run(['send-approved', path, digest]).stderr, /no current subscription/);
});

test('concurrent consent updates preserve all events for a number', async (context) => {
    const { state } = setup(context);
    const events = ['one', 'two', 'three', 'four'];
    const record = join(state, 'sim-' + simulated);
    await Promise.all(events.map((event) => new Promise((resolve, reject) => {
        const child = spawn(binary, ['simulate-inbound', simulated, event, 'START'], {
            env: { THIS_NOW_STATE: state },
            stdio: 'ignore',
        });
        child.once('error', reject);
        child.once('close', (code) => code === 0 ? resolve() :
            reject(new Error('consent update exited with code ' + code)));
    })));
    const recorded = readFileSync(record, 'utf8').trimEnd().split('\n')
        .map(line => line.split('\t')[1]);
    assert.deepEqual(recorded.sort(), events.sort());
});

test('withdrawal is durable and a later START cannot revive an old approval', (context) => {
    const { run, active, preview, save, state } = setup(context);
    active(simulated, 'first');
    const [path, digest] = save(preview('autumn', simulated).stdout);
    active(simulated, 'withdraw', 'STOP');
    const reason = join(state, 'refused-' + digest);
    const sent = join(state, 'send-sim-autumn-' + simulated);
    for (let i = 0; i < 2; ++i) {
        const denied = run(['simulate-send', path, digest]);
        assert.equal(denied.status, 1);
        assert.equal(denied.stdout, '');
        assert.equal(readFileSync(reason, 'utf8'), 'withdrawn\n');
        assert.equal(existsSync(sent), false);
    }
    active(simulated, 'renewed');
    assert.match(run(['simulate-send', path, digest]).stderr, /subscription changed/);
    assert.equal(readFileSync(reason, 'utf8'), 'withdrawn\n');
    assert.equal(existsSync(sent), false);
    const [fresh, approval] = save(preview('autumn', simulated).stdout);
    assert.notEqual(approval, digest);
    assert.equal(run(['simulate-send', fresh, approval]).status, 0);
    active(simulated, 'withdraw-again', 'STOP');
    assert.equal(run(['simulate-send', fresh, approval]).stdout, '');
    assert.equal(readFileSync(sent, 'utf8'), approval + '\tsimulated\n');
});

test('a pending dispatch cannot be handed to the sender twice', (context) => {
    const { run, active, preview, save, state } = setup(context);
    active(simulated, 'opt-in');
    const [path, digest] = save(preview('autumn', simulated).stdout);
    const sent = join(state, 'send-sim-autumn-' + simulated);
    writeFileSync(sent, digest + '\tpending\n');
    const repeat = run(['simulate-send', path, digest]);
    assert.equal(repeat.status, 1);
    assert.equal(repeat.stdout, '');
    assert.equal(readFileSync(sent, 'utf8'), digest + '\tpending\n');
});
