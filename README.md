# this_now

a poem, not daily but irregularly. for when you've forgotten that you're alive (and other people are, too)

A reader texts START to subscribe and STOP to leave. Choose a poem and an
occasion when there is something worth sending. Each send follows a preview
of the recipient and exact message.

## Try it locally

Build with ICK, Make, and pkg-config using libcurl and OpenSSL development
files. Run `make check` from the checkout with Node 22 or later. Node runs the
test harness. The application is a single C executable.

Set `THIS_NOW_CATALOG` to the checkout's `catalog` directory and
`THIS_NOW_STATE` to an absolute path for a directory owned by the process user
with mode 0700. Pass the same state path to the web server and the operator.

| Command | Arguments |
| --- | --- |
| `render` | Poem ID |
| `simulate-inbound` | Simulated number, unique event ID, START or STOP |
| `simulate-preview` | Occasion ID, simulated number, poem ID |
| `simulate-send` | Saved preview path, SHA-256 of the preview |
| `preview` | Occasion ID, subscribed number, poem ID |
| `send-approved` | Saved preview path, SHA-256 of the preview |

Use a fictional number such as `+12025550101` for simulation. Run
`simulate-inbound` with START, save the output of `simulate-preview` to
`preview.sms`, and pass that file and its SHA-256 to `simulate-send`.
Run `simulate-inbound` with a new event ID and STOP. The saved preview now
fails the subscription check. The simulator writes delivery to standard
output and records it in the state directory.

## Catalog

`catalog/poems.tsv` specifies the title, poet, source credit, reading URL,
optional text file, and optional follow-up poem ID. A dash means the field is
absent. A text file contains the exact UTF-8 lines to send for an edition
cleared for distribution. If the full message would exceed 420 UTF-8 bytes,
the formatter keeps the title, poet, credit and reading link and omits the
poem text. The threshold is an editorial limit. SMS segment counts depend on
encoding and carrier behavior. The opening selections and Frost pairing come
from [issue #1](https://github.com/bl4ckb4ll/this_now/issues/1). The author of
the Tumblr post titled “dt” still needs confirmation.

## Twilio connection

Use a dedicated Twilio Messaging Service with a two-way SMS sender and
Advanced Opt-Out. Use an HTTPS web server that supports CGI to expose the
executable at a single POST URL. Configure Twilio to send inbound messages
to that URL. Set:

| Setting | Value |
| --- | --- |
| `THIS_NOW_WEBHOOK_URL` | Exact public HTTPS webhook URL registered with Twilio |
| `TWILIO_ACCOUNT_SID` | Account for the Messaging Service |
| `TWILIO_MESSAGING_SERVICE_SID` | Dedicated service for this_now |
| `TWILIO_AUTH_TOKEN` | Account secret used for signature validation and API authentication |
| `THIS_NOW_LIVE_ENABLED` | Set to `yes` in the operator environment only for approved live sends |

Expose only the CGI webhook. Keep subscriber files and credentials out of
the document root and the repository. The CGI validates Twilio's signature
and checks the account and service before updating consent. It sends empty
TwiML and leaves carrier keyword replies to Twilio. Review those configured
reply texts before connecting the sender. Publish the opt-in instructions
with the service name, irregular frequency, STOP instructions, and a help
contact alongside the number. Configure the sender for the applicable
destination and carrier requirements.

Keep `THIS_NOW_LIVE_ENABLED` off by default. For an approved live send, save
a preview containing the occasion ID, recipient, latest consent event ID
and body. Only the body goes to the recipient. Generate a fresh preview
after each new START, including after a STOP followed by START. Older
previews without the consent line are invalid. The first refusal for a
withdrawn or changed subscription is saved under `refused-<preview digest>`.
Supply the SHA-256 of the entire saved preview
to `send-approved`. The command checks consent again under the same lock
used for inbound changes. A STOP already recorded locally suppresses the
send. A message already submitted to the provider can still arrive. Each
occasion and recipient can be submitted once. An interrupted send leaves a
pending or unknown record. Reconcile it against Twilio before attempting
another send. An HTTP 201 records provider acceptance. Handset delivery is
a separate result.

## Android

The next stage is remote push with application DEX generated directly from
Idriç and no bundled native libraries, using the same catalog. Its acceptance
test is remote delivery with the app closed on the C67 and opening the
correct poem when the notification is tapped.
