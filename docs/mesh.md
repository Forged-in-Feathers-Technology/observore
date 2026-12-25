# Nodes that warn each other

Several boards in one household can tell each other what they have seen. Off by
default, in tiers: listen, warn, say where, sign, count, and share the
household census.

## The mesh, end to end

This is the whole mesh as built. Every tier is off by default unless its line
says otherwise, and each line links to the section that holds the detail.

- **Listen.** Every build hears its neighbours' warnings. It is receive-only
  and free, because the radio is already scanning. See [Hearing other nodes,
  without becoming findable](#hearing-other-nodes-without-becoming-findable).
- **Warn.** `CONFIG_OBSERVORE_MESH_TX` is off by default and compiled out
  without it. A node warns only about what it would report to its owner, from a
  fresh random address, every 90 to 150 seconds. See [Warning the
  neighbours](#warning-the-neighbours). A receiver sharing the household secret
  counts each of your nodes once; without it, every new address is another peer
  detector until it ages out.
- **Say where.** A warning may carry a coarse position, about 2.8 m, from
  `/api/nodepos` or a GPS fix. Received, it reads as an approximate distance and
  compass bearing, or as `position known`. See [Warnings that say
  where](#warnings-that-say-where) and [How a received position
  reads](#how-a-received-position-reads).
- **Sign.** One household secret marks the owner's own nodes as trusted. See
  [Warnings your own nodes signed](#warnings-your-own-nodes-signed).
- **Count.** A trusted node adds 3 per class, stopping at the class's own
  weight. All strangers together add 1 per class, and 2 in all. Peers add 6 at
  most. Nothing a peer sends lowers a score, quiets a device or touches a
  protected class. See [What a warning adds to the
  score](#what-a-warning-adds-to-the-score).
- **Share the household census.** The ESP-NOW census exchange,
  `CONFIG_OBSERVORE_MESH_CENSUS`, exists only on ESP32-S3, C5 and C6 builds and
  is off at first boot. A window opens once a day for at most 30 seconds, and
  listen only emits nothing. See [Sharing the household
  census](#sharing-the-household-census).
- **The half-weight household rule.** What the household rule does to an
  identity at the address ceiling, and what it did in the field, is in
  [Learning the furniture, then acting on it
  carefully](ignoring.md#learning-the-furniture-then-acting-on-it-carefully).

Strangers may raise noise, only the owner's own nodes may lower anything, and a
protected class is always reported.

## Warning the neighbours

Several nodes see more than one does, and a second vantage point is the
discriminator this project keeps failing to find on its own — three revisions
of the `tailing` class each reached for a property of the *suspect* when the
useful question was always about the surroundings
([#132](https://github.com/Forged-in-Feathers-Technology/observore/issues/132)).
The listening half shipped first: a node hears its neighbours' warnings and
costs nothing to do it, because the radio is already scanning.

`CONFIG_OBSERVORE_MESH_TX` is the other half, and it is **off by default**.

**What it spends is the property this device is built on.** Everything else
here is receive-only. A node that warns can be found by direction-finding, and
"there is an observer here" is the one thing a counter-surveillance device
should not announce. There is an irony to pay for as well: this project
classifies SquachWatch as a `peer-detector` precisely *because* it announces
itself in mesh mode, so a warning Observore becomes a peer-detector in
somebody else's device — including another Observore.

**Off means the capability is absent, not disabled.** The option selects
NimBLE's broadcaster role, so without it the code that advertises is not
compiled and there is no runtime path to an emission. That is worth more than
a boolean somebody could flip, and it is the same construction that keeps
automatic suppression out of the monitors: by not having the caller.

**A node with nothing to warn about stays silent.** It transmits when it has a
finding worth passing on and not otherwise, so an idle node is exactly as
quiet as a build without this.

What it will not warn about, and why each one matters:

- **anything with its monitor off** — the owner said stop reporting this, and
  a warning is a report that leaves the box
- **anything the census quieted** — household furniture is the owner's own
  household, here or on the owner's other nodes, and is not a judgement to pass
  to neighbours: broadcasting it asks them to carry a verdict about a room they
  cannot see
- **anything worth no points** — a peer detector or a fixture is a fact about
  the room rather than a threat in it, and the cheapest attack on a mesh is to
  fill it with true but useless statements

One finding per burst, the heaviest currently in front of the radio. The
findings list is already filtered by the monitors and the census, so the thing
warned about is exactly the thing this node would report to its owner: it
never tells a neighbour something it would not tell the person holding it.

**The address is random and regenerated every burst.** The payload's node id
is sixteen bits and deliberately coarse; leaving the device's own BLE address
on the air would undo that, because an address that does not change says "this
same box was here yesterday" to anyone keeping a list. A fresh non-resolvable
address says only "an Observore is near", which is the claim being made on
purpose.

**The interval is randomised**, 90 to 150 seconds. A fixed cadence is itself a
fingerprint: something listening for a beacon every ninety seconds exactly has
an easier job than something listening for one in a window.

**It says so while it is doing it**, in the three places that cannot be
missed: the coloured band on the glass carries a hexagon *and the peer count*,
the system page says `mesh  warning, N peers in range` or `listen only, never
transmits`, and `/api/status` reports `peers: {nodes, warnings, tx, points,
trusted_points, stranger_points}`, where `nodes` counts distinct node ids and
the three point figures are what other nodes added to the score. The
count matters more than the state — `⬡0` means the exposure is being paid for
and nothing is coming back, and an on/off mark hides exactly that case.

The hexagon is real work rather than a character. `tools/gen_font.py` renders
DejaVuSansMono into an 8×16 cell and covered printable ASCII only, so there
was no hexagon to print and the band said `TX` instead. Icons now follow
ASCII in the table, rendered from the *proportional* face — because the
monospace one has no hexagon and draws U+2B21 as its `.notdef` rectangle.

That nearly shipped as a rectangle labelled "mesh". Pillow reports a mask size
of (8, 12) for the missing glyph, which looks like a glyph until you print the
pixels. Three things came out of it:

- **The generator refuses to emit a notdef box.** It renders U+FFFF — a
  noncharacter no font has — and any icon whose bitmap matches it stops the
  build.
- **The header shows the shape.** Each icon is emitted with an ASCII-art
  drawing above it, so the glyph can be reviewed without a screen, which is
  the only way the rectangle was caught in the first place.
- **A host test refuses the shape of that failure** without pinning the exact
  bitmap: a rectangle's top and bottom rows are the same long run, and a real
  icon tapers. Re-rendering at another size should not fail a test; drawing a
  box should.

Raising the table's last code to 0x7F also made the compiler find a latent
bug: `char` is signed on both toolchains, so `ch > OBSERVORE_FONT_LAST` became
always-false and `-Werror=type-limits` refused it. Both glyph routines — the
panel's and the round watch face's — took a signed `char`, so the *second*
icon added would have arrived as a negative number and drawn a question mark.
Both take a `uint8_t` now. #132 said the mesh mark would not be the last icon
this project wants; adding one is a line in `ICONS` and sixteen bytes.

## Warnings that say where

A warning that says *what* is worth less than one that says *what, and
where*. The wire format has carried a position since the first version and
the receiver has decoded it since — and nothing ever filled it in, so every
warning this project sent for its first several releases was positionless.
The field was shipped, tested, and dead at the sending end.

It is filled from a position the **owner gives the node**, not from a sensor:

```
POST /api/nodepos?lat_e7=515074000&lon_e7=-1278000
GET  /api/nodepos      -> {"ok":true,"set":true,"lat_e7":515074000,...}
POST /api/nodepos?clear=1
```

Degrees times ten million, because that is what the wire carries and because
a decimal point in a query string is a rounding argument nobody needs. 51.5074
is `515074000`.

### Why the owner first, and a GPS second

A stationary node knows where it is the moment somebody tells it, and most
nodes are stationary — that is the premise of learning what is normally
around. A GPS costs a part and a UART and is fitted to one board profile, so
it is the second source, not the prerequisite.

Where there is a receiver, a fix fills the position in when nobody has set
one. The owner's answer wins when there is one: a typed position is a
deliberate statement about where a node lives, and silently overriding it
with a receiver that has just acquired a marginal fix would make the setting
look broken. A node that moves is a node nobody pinned, and that is the case
the GPS branch is for.

The NMEA parser had been reading straight past the coordinates for several
releases. It was written to set a clock, and the position was sitting in the
same GGA sentence the whole time.

Two things about reading it that are easy to get wrong:

- **NMEA glues degrees to decimal *minutes*** — `ddmm.mmmm`, not decimal
  degrees. `5557.1980` is 55 degrees and 57.198 minutes, which is 55.9533
  degrees and not 55.5720. Reading it as a decimal degree is wrong by up to
  forty per cent of a degree, which is tens of kilometres, and looks entirely
  plausible.
- **A module without a fix may still fill the fields** with the last thing it
  believed. Quality zero means no position here, whatever the fields say,
  because a stale fix broadcast as current is worse than sending none. Losing
  a fix clears the position with it.

### There is no default, and that is deliberate

Unset means warnings go out exactly as they did before. Nothing is inferred
from a timezone, from an IP, or from anything else: broadcasting where a
detector is sitting is its own hazard, and a device that guessed would be
making that choice on the owner's behalf.

It is also only ever sent by a node that is already transmitting. Mesh
broadcast is off by default, and off means the advertising code is not
compiled in — so setting a position on a silent node changes nothing about
what leaves it.

### Coarse on the wire, with no setting to make it finer

Stored exactly, transmitted divided by 256 — about 2.8 metres. There is no
option to send more precision, because a node broadcasting its exact location
would be offering a resolution that only helps somebody looking for it.

The validity rule is one function, `observore_peer_position_usable()`, shared
by the encoder and by whatever stores a position, so a coordinate refused at
transmit time is refused at the point a person typed it instead. Null Island
is excluded: 0,0 is in the Gulf of Guinea and is overwhelmingly more likely to
be an unset field than a node on a buoy.

### Reading them back

`GET /api/peers` lists the standing warnings — node, class, age, whether the
sender was trusted, and the position when one was sent. The function behind
it, `observore_peer_recent()`, existed and was host-tested and had **no caller
in the firmware**: a node could report that three neighbours were warning and
nothing could say what about. Counting is not reporting, and a position that
cannot be read back is not worth sending. Each warning there also carries
`where`, `dist_m`, `dir` and `far`, described in
[How a received position reads](#how-a-received-position-reads).

### How a received position reads

A position on the wire is only coordinates. What a person needs is how far
away the sender is and which way to look, so a node that knows its own
position (`POST /api/nodepos`, or a GPS fix when none was typed) turns a
received one into an approximate distance and an eight-point compass bearing
from itself to the sender, for example `~120 m NE`. Eight points, not sixteen,
because sixteen would claim more than two coarse positions hold.

**Distance bands.** The distance is rounded to the nearest 10 m under a
kilometre, shown with one decimal from 1 to 10 km, and in whole kilometres
beyond that. Ten metres is the floor because a position typed to four decimals
is only good to about 11 m, and the sender's end is cut to about 2.8 m on the
wire. The value is rounded before the band is picked, so 995 m reads `~1.0 km`
and never `~1000 m`. Every distance starts with `~`.

**Nearby.** Below `OBSERVORE_PEER_NEARBY_M` (20 m) the reading is `nearby`,
with no direction. At that range the two ends' errors are as large as the
distance, and the arrow would point into the wrong sector more than a quarter
of the time; a confident wrong arrow is worse than none.

**Far for BLE.** Above `OBSERVORE_PEER_FAR_M` (2 km) the distance is shown with
`(far for BLE)` after it, not hidden. No BLE hearing reaches that far, so one
of the two positions is wrong, a mistyped position or a bad fix, and showing
the number is what makes the mistake visible. The screen, which has less room,
says `(far)`.

**Without a position of its own.** A node that does not know where it is cannot
measure anything. It says `position known` for a trusted sender and
`position claimed` for a stranger, so the reading still tells you that the
warning said where it came from.

**A stranger's position is its claim.** Anyone can broadcast a position, and
an unsigned one costs nothing to forge, so a stranger's reads `claims ~120 m NE`
in the console and in history and is never drawn on the screen. All strangers
warning about one class count as one voice, so a folded voice reads as a count
rather than as one sender's position, for example `3 nodes, 2 with position`;
the individual claims stay listed in `/api/peers`. A warning that adds no
points still gets a reading wherever it is listed: a position says something
about the sender whether or not the warning counted.

**Where it appears.**

- `/api/peers`: each warning carries `where` (the text), and `dist_m`, `dir`
  and `far` when there is a distance or a bearing.
- The console's Mesh warnings and Peer reports this boot tables, in a `where`
  column.
- `/api/history`: each peer event carries `where`, computed when the page is
  read against whatever this node knows then, so clearing this node's position
  turns a distance back into `position known`. Coordinates are never listed.
- The serial log's peer report line.
- The card's detail text for a trusted peer report, as words and never as a
  coordinate, because a card is read anywhere.
- The screen, for trusted rows only. On the 3.5-inch panel each trusted row
  carries its reading on the same row. Narrower panels have two rows to spare
  for peers, so one dim line goes under the first peer row, the one that
  explains the band's colour, and the other rows' readings are in the console
  and in history. When local findings fill the screen the second peer row is
  the one dropped for that line; the band's `+N peer` total still counts it.

**A position never changes the score.** It is display only, for friends and
strangers alike: a forged position cannot raise or lower anything, and the host
suite proves the points are identical with and without positions. Only the
newest warning's position from a sender is shown; nothing tracks movement.

## Warnings your own nodes signed

`trusted` was permanently false until now: the field existed so the parser
would know a tag might follow and not mistake it for payload, and nothing
could ever set it. One household secret fills it in.

**One shared key, not a keypair each.** Per-node keys would need a pairing
step for every pair of boards, and a key id inside a four-byte field that is
already the thing holding a signed, positioned warning inside a 31-byte
legacy advert. A household secret needs no pairing, and revocation is "change
the key on the nodes you still trust", which for a handful of boards is a real
answer rather than a shrug. The cost is stated rather than hidden: one
compromised node compromises the tier, because every node holds the same
secret.

In **Mesh warnings** or the census exchange panel, paste 64 hex characters
or select **generate** to create a secret in the browser. Select **copy**
before **save secret**, then paste the same secret on every other node.
Saving clears both fields. **Clear secret** removes it from this node.
Changing or clearing the secret empties this node's peer census and keeps
its own observations. Use a trusted network because the console uses HTTP.

The console uses `POST /api/mesh?key=<64 hex characters>`. An empty key
clears it. The secret is stored in
NVS and **never read back**, like the notifier tokens — `/api/status` reports
`peers: {..., trusted, key}`, where `key` is only whether one is set. Nothing
serves it, because a key served over the LAN is a key on the LAN, and until
[#11](https://github.com/Forged-in-Feathers-Technology/observore/issues/11)
that LAN is plain HTTP. For the same reason the device does not *generate* one:
showing a secret would mean a second ritual like the console password's serial
print, and taking a key the owner already has avoids inventing it.

**Why thirty-two bits of tag is enough.** Truncated HMAC-SHA256. A blind
forgery succeeds about once in four billion, and the receiver already refuses
a sequence that does not advance, so an attacker cannot grind against a live
node. More to the point, the asymmetry bounds the prize: a stranger may warn
and nothing may silence, so forging a tag buys *more weight* on a warning,
never blindness — and not much weight, since a forged tag is one trusted voice,
which lifts a board to caution at most (see
[what a warning adds to the score](#what-a-warning-adds-to-the-score)). What it does not survive is a weak key — a four-byte tag
confirms an offline guess — so the key wants to be long and random rather than
a passphrase somebody chose.

**Verification uses the bytes that arrived**, not a re-encoding of the parsed
fields. Re-encoding would mean any difference between sender and receiver — a
clamped age, a quantised coordinate — failing verification and reading as a
forgery. `observore_peer_tag_span()` hands back exactly what was signed, and
refuses a payload that claims a tag which did not arrive, because verifying
against bytes past the end of a buffer is the obvious attack on a truncated
advert.

**If signing fails, the warning goes out untagged.** A tag of zeroes is still a
tag to a receiver, and one that fails to verify is indistinguishable from an
attack. Better to be a stranger than to look like an attacker.

Verified across two boards, in three states seven minutes apart:

| the two nodes | nodes | warnings | trusted |
|---|---|---|---|
| same key | 1 | 1 | **1** |
| different keys | 1 | 1 | **0** |
| same key again | 1 | 1 | **1** |

The middle row is the one that matters. `trusted` falls to zero while `nodes`
and `warnings` stay at one: the warning is still heard, still counted, still
reported — just not trusted. And it recovers, so the tier does not latch.

**A trusted warning raises the score, by a bounded amount.** The tier was made
real and visible before it was allowed to act, which is the order the census
took; the amount is set out in
[What a warning adds to the score](#what-a-warning-adds-to-the-score).

Signing a warning does not require a position. A sender can include a
[position set by the owner or obtained from GPS](#warnings-that-say-where).

## What a warning adds to the score

**A warning is a second, separate term in the score, added after the local
sum.** It names a class, not a device, and nothing on this node saw it, so it
never becomes a row in the device table. It is only ever added, which is the
whole reason no warning can lower a score, quiet a device or change what a
protected class reads.

The numbers, all of them in `main/observore_peer.h` where the build refuses
to compile if they are retuned out of the corner they have to sit in:

| constant | value | what it bounds |
|---|---|---|
| `OBSERVORE_PEER_TRUSTED_POINTS` | 3 | what one trusted node adds, per class |
| `OBSERVORE_PEER_STRANGER_POINTS` | 1 | what all strangers about one class add, together |
| `OBSERVORE_PEER_STRANGER_CAP` | 2 | every stranger point, across every class |
| `OBSERVORE_PEER_CLASS_CAP` | 6 | the most any one class can get from peers |
| `OBSERVORE_PEER_TOTAL_CAP` | 6 | everything peers add, one alert at most |
| `OBSERVORE_PEER_STALE_AGE_S` | 255 | the sender's age at which a warning counts nothing |

**Trusted nodes add 3 each, per class, and a class stops at its own weight.**
Three is the one value that lets a single friend reach caution, keeps a single
friend below alert, and lets two agreeing friends reach alert. A class's peer
points also stop at the smaller of the class cap and the class's own weight, so
a friend's warning stands in for one sighting rather than for a crowd of them,
and all peer points together stop at 6. One node repeating itself about the
same class adds nothing more: it renews the hold and adds nothing.

**One friend cannot raise an alert on their own.** One trusted node about a
class this node does not see lifts the board to caution at most, and one
trusted node confirming a class worth less than an alert stays below alert too.
Two or more distinct trusted nodes may alert, but only about a class that is
worth an alert by itself. Because each class's peer points stop at its own
weight, two friends warning about a tracker, smart-glasses, drone or hunter
that this node does not see reach 3, caution, never alert: **only alpr,
bodycam and deauth-flood can reach alert from peers alone.** Local evidence
that alerts on its own still alerts, and a friend's warning does not take that
away.

**Strangers are one voice per class, and a quiet one.** All strangers about a
class together are worth 1 however many node ids they invent, all classes
together are worth at most 2, and they only attach to a class this node already
counts. They can never change the level: in practice a stranger adds at most
1, because a second counted class already puts the board at alert and there is
no room left under it. The rule does not lean on that. Strangers are only ever
given the room left in the level the score is already in, so even a counted
class that scored below its weight cannot be lifted over a level boundary by
them.

**"Counts" means a device of that class is in the current sum.** A device the
census has quieted does not confirm a stranger's warning, because it is not
counted; and every class a warning can score is protected, so the census never
quiets one of them in the first place.

**Only some classes score.** Tracker, smart-glasses, drone, hunter, alpr,
bodycam and deauth-flood are worth caution or more, and those are the ones a
warning can add to. Camera, fleet-telematics, accessory, follower, tailing and
anything unidentified are heard and shown, with 0, and add nothing: a warning
about a fixture is a fact about the room, and the cheapest attack on a mesh is
to fill it with true but useless statements.

**A warning about a class whose monitor is switched off here adds nothing from
any peer, trusted or not.** Switching a monitor off on this node also switches
off what any peer can add for that class, which is the promise
[docs/detecting.md](detecting.md) already makes: nothing automatic, a mesh peer
included, overrides the owner's off switch. The warning is still heard and still listed, as not counted and
labelled `monitor off here`, so the silence is visible rather than assumed.

**A warning holds, then it stops.** It counts while its age plus the time since
this node heard it is under 300 seconds. An age of 255, the sender's saturated
"a while ago", counts nothing, because a sender keeps announcing a device for
up to half an hour after it last saw it and every receiver would otherwise hold
the points for a threat that has left. There is no fading: the full value
until the hold ends and then none, because the score has no accumulator to
bleed.

Six scenes, each checked by the host tests:

| what this node sees | what peers say | score | level |
|---|---|---|---|
| nothing | one friend: a bodycam | 3 | caution |
| nothing | two friends: a bodycam | 6 | alert |
| nothing | two friends: a Flipper (hunter) | 3 | caution |
| a Flipper | one friend: a Flipper | 5 | caution |
| a Flipper | two friends: a Flipper | 6 | alert |
| a Flipper | any number of strangers: a Flipper | 4 | caution |

**Where it shows.** `/api/status` `peers` carries the three point figures,
`/api/peers` lists every held warning with its counts, points, whether it was
seen here and why it did or did not count, `/api/history` `peer_events` holds
what peers added during this boot (RAM only, and gone on reboot; when the history
body fills first the list is left out and `peer_events_omitted` is `true`, and the
console says it was not shown rather than that there were none), the console
banner and findings table and its Mesh warnings panel, the coloured band and
rows on a screen board, the log line when a level changes, the notification
note, and one card row per trusted report. Every place that lists peer points
names the node and whether it was trusted. The stranger voice is named by its
lowest node id, the one the rule picks, with how many stranger nodes it speaks
for, so the same warnings read the same whichever order they arrived in.

**Known limits, said plainly.**

- A captured trusted warning that is replayed after its hold counts again. It
  is still one node, so it lifts a board to caution at most; the table
  refuses a repeated sequence only while the entry is live, and accepts it
  again once the entry has expired.
- A forged tag is one trusted voice. Thirty-two bits is not a strong
  signature, and what keeps a forgery cheap to survive is the bound above, not
  the tag.
- Two friends whose sixteen-bit node ids collide count as one node. That errs
  low: the board hears less than it was told, never more.
- A friend can also share this node's own sixteen-bit id. During a census
  exchange the receiver counts each authenticated frame with that id under
  **own id** and skips its entries. The count measures frames, so one friend
  can account for several in a window.

## Sharing the household census

A node learns the furniture of one place over days: the doorbell, the printer,
the household's own phones. With more than one node at home, each learns its
own corner, and a device that is furniture to the household can still be
reported on a node that has not yet seen it three days. The census exchange
lets the owner's own nodes tell each other what each has learned, so a device
that is household on one node stops being reported on the others. It is a
second thing this project can transmit, so it follows the same rules as the
warnings: it is off by default, it is absent from a build that does not ask for
it, and it says so while it runs.

No census rule is loosened by it. Membership is still earned over distinct
days, protected classes are still always reported, and a stranger still cannot
quiet anything; only a node holding the household secret can add a day.

### What it costs, and how to turn it on

`CONFIG_OBSERVORE_MESH_CENSUS` is **off by default and absent from every board
profile**. A build asks for it by layering `boards/mesh-census.defaults` after a
board profile. Without it the exchange code is not compiled, so a stranger has
no path to the radio window at all, and the option is independent of
`CONFIG_OBSERVORE_MESH_TX`.

It exists only on ESP32-S3, C5 and C6 builds. The classic ESP32 is excluded on
purpose: its household secret sits in plaintext NVS, so a key lifted from a
stolen board could forge census that quiets devices on every node. On those
profiles the option resolves off however it is requested, and the build gate
proves that from the resolved sdkconfig rather than from the defaults file.

Even in a build that has it, the exchange is **off at first boot**. The console
has three modes: off, listen only and exchange. Turning either of the other two
on needs the household secret to be set first. A node in exchange mode can be
found by direction-finding while it transmits, which is the cost the warnings
carry too. Listen only emits nothing: it hears the owner's other nodes and
merges what they say, and keeps that node's passivity.

### The window

The exchange happens once a day, at a time the owner sets (default 03:30, which
is outside the hour that daylight saving skips or repeats), on a household
channel the owner sets (default 1; 2.4 GHz channels 1 to 13; the same on every
node). A window lasts at most 30 seconds, and that is a number the compiler
holds the code to. While it is open the Wi-Fi patrol pauses, and BLE keeps
scanning, so the node is never fully blind.

A node on the uplink or serving the console leaves its network for the window
and returns afterwards; the console cannot be reached during it, and says
afterwards that it was away and for how long. With no clock there is no window,
the rule the census already follows for days.

A window needs one free block of 8 KB of internal memory when it opens. With
less, the node skips the window, stays in patrol and tries once more about ten
seconds later, still inside the twenty seconds a window may start in. If that
fails too it goes back to what it was doing and keeps scanning, and the
console's exchange panel says the last window was skipped and how much memory
was free. A window that never opened is not counted as run. After three days in
a row on which the window was refused for low memory and never opened (a second
try that could not run in time counts the same as one that failed), the node
stops leaving its network at the window time. The panel then says it stopped and
why, and a reboot, a window opened by hand, or saving the exchange settings
makes it try again. The count is kept in memory only, so a node that reboots
every day keeps trying. Some boards with a screen never have that much: the
Waveshare ESP32-S3 1.85" runs with under 2 KB free in one block even without
the exchange, so it can be built with the exchange and still never take part,
and it stops trying after three days. Pair it with a headless node for
listening and exchanging, or leave the exchange out of its build.

For setup there is "exchange now". Pressing it on two nodes within about 20
seconds of each other pairs them. A hand-opened window cannot follow another
within five minutes, so a person or a script on the network cannot keep patrol
switched off.

Provisioning a node over USB (from the web flasher, through Improv) takes the
radio first. A window that falls due while it runs does not open and is not used
up: if provisioning ends inside the twenty seconds a window may start in, the
window opens then, and otherwise that day's window is missed rather than run
late, when the other nodes would no longer be listening. If a window is already
open, provisioning waits for it to close, and should one still be open after 35
seconds it answers with an error and keeps the network that was stored before.

While the window runs the node says so where a person at the device can see it:
the coloured band on a screen reads the countdown beside the level and the
score, a headless board's LED gives a double wink once a second (cyan on a pixel) while the level is clear, and the log says it; a caution or an alert keeps its own rhythm through the window, because announcing a transmission must never hide a threat; a board with no LED has the console and the log. The
console shows the scheduled window beforehand and the result afterwards, never
during it. Each window leaves one row on the card where there is one, and the
last window's result is in the console's history.

### What goes on the air

Each frame is encrypted and authenticated with AES-CCM, under a key derived
from the household secret with a label used for the census and nothing else. An
outsider can see that a node transmits, not what the household owns.

A node sends only what it saw itself, and never relays what a friend told it,
so every day traces to the node that saw it and nothing can loop between nodes.
A node with nothing to share sends nothing.

**Sent** counts entries in frames the radio confirmed sending. A full round
means every chunk of the snapshot was sent. If a round stops partway through,
its confirmed entries still count. A broadcast cannot tell you who received
it. If a confirmation is late, the node keeps listening and holds off
further sends until it arrives. A success reported before the window closes
still counts.
Frames carrying an unsupported protocol version have their own count so a
mixed-version household can distinguish them from malformed frames.

A frame that fails authentication or the day check is counted, and nothing else
is kept from it, not even the sender's address. Frames from other ESP-NOW
devices are counted as other traffic. ESP-NOW exists only between the opening
and the closing of a window, so outside one nothing can deliver a frame to the
node at all.

### How a friend's census counts here

Days add up across your nodes as distinct days: the same evening on two nodes is
one day, and three distinct days in the 16-day window still make an identity
household. Addresses add up as well, and can only push an identity toward half
weight. Protected classes are always reported, as they are on one node. A
friend's contribution fades only by its days ageing out, which takes about two
weeks after a node is unplugged, and a friend's table never costs this node an
identity it learned itself.

It is shown wherever suppression is shown. The bar reads "3 quiet, 1 via mesh",
where the one is part of the three; a half-weight device caused by friends adds
"1 half via mesh"; the system page splits both totals; the console's census
table marks identities that came from friends and names their node ids; a
half-weight finding reads "half weight, household via mesh"; and the
notification note says how many were quieted as household and how many via mesh.

A device quieted because of a friend's days is also left out of this node's BLE
warnings, for the same reason as one quieted locally: both go through the same
verdict. That means a friend's census changes what the mesh says, which is
consistent, and worth knowing.

### Clocks and timezones

A census day is a local calendar day. Set the same timezone and the same clock
source on every node. A difference of one day between nodes is tolerated and two
are refused. Nodes in different zones can count one evening as two days, because
a day number is not sent with its zone; the console shows each node's zone next
to the exchange status so the mismatch can be seen.

### Forgetting, and changing the secret

"Forget peer census" in the console empties what friends reported and keeps
this node's own. Changing or clearing the household secret empties it too, at
once and again at the next boot or window, and the console says why it emptied.

### What is stored

Two settings: `cxsettings` holds the mode, the time and the channel, and
`peercensus` holds what friends reported. The peer table holds 64 identities on
ESP32-S3 builds, 30 on C5 and C6 boards without a screen and 21 on those with
one, 36 bytes each, and is written at most once
a window and only when it changed. On ESP32-S3 builds the table and the
window's working buffers live in PSRAM, so the exchange takes almost none of
the internal memory that Wi-Fi, BLE and the console share; on C5 and C6 they
are fixed in internal RAM, inside a budget checked at build time. It is encrypted at rest on these chips. It is
a table of its own, so it can never push out an identity this node learned
itself.

The last window's result is kept in memory, on the card and in the log; on a
board with no card it does not survive a reboot.

### What it does not defend against

- **Somebody holding the household secret.** One compromised node compromises
  the tier. The remedy is changing the secret on the nodes you still trust.
- **A replay of a captured authentic frame within the day tolerance.** It can
  only re-deliver days that really happened, because the merge only adds.
- **Timing so far apart that the windows do not overlap.** Nodes whose clocks
  disagree by more than the window cannot meet; nothing wrong is merged, the
  exchange simply does not happen.

## Hearing other nodes, without becoming findable

Another Observore in range can warn this one about what it has seen. **This
half only listens.** The device already scans BLE continuously, so hearing a
neighbour costs nothing and adds no exposure — which is the whole reason
receiving comes first.

Transmitting is a separate opt-in, `CONFIG_OBSERVORE_MESH_TX`, absent from
every default build (see [Warning the neighbours](#warning-the-neighbours)). A
node that broadcasts becomes findable by direction-finding, and *there is an observer
here* is the one thing a counter-surveillance device should not announce. So a
**receive-only node is a first-class configuration**, not a degraded one: it
benefits from every warning in range and emits nothing.

**Strangers may warn; only friends may silence.** A warning from a node this
device cannot authenticate can draw attention and can never quiet anything.
That asymmetry is what makes an open mesh survivable — an adversary standing up
ten invented nodes produces *noise*, never blindness, and noise is recoverable
in a way that silent suppression is not. It holds by construction: there is no
suppression path at all, and a stranger's warning adds at most one point on a
class this node already counts — folded to one voice however many ids appear,
never enough to change the level, never a way to quiet anything
([the rule](#what-a-warning-adds-to-the-score)). The device says what it heard
and whose it was, and a person decides.

A warning rides in manufacturer-specific data under company `0xFFFF`, the SIG's
reserved non-production ID, with four magic bytes that make it specific —
`OBW1`. That is the same arrangement SquachWatch uses, because the company ID
alone means nothing: every hobby project made the same honest choice. There is
a test that adding ours did not shadow theirs.

It arrives as a `peer-detector`, which [#132](https://github.com/Forged-in-Feathers-Technology/observore/issues/132)
predicted against this project before any of it was built — *a meshing
Observore becomes a peer-detector in somebody else's device, including ours*.
What is new is that the finding says what the neighbour was warning about:

```
peer-detector   Observore node   warns drone 51.5074,-0.1278   -48 dBm
```

Four details of the format earn their place:

- **A sequence that must advance**, compared modulo the space rather than
  arithmetically. Repeating somebody's warning back at them forever is the
  cheapest attack on a table like this, and a plain greater-than would silence
  a node permanently the first time its counter wrapped or it rebooted.
- **One entry per node and trust.** A node repeating itself must not be able to
  fill the table and push other nodes out. Strangers are evicted first and can
  never evict a live trusted entry, and a stranger who uses a friend's id gets
  an entry and a sequence window of its own, so it cannot overwrite the
  friend's or make the friend's next warning look like a replay.
- **Warnings expire**, after five minutes. A warning is about *now*; one kept
  for ever would let a single sighting look like a standing alarm.
- **A version we do not know is refused.** Unlike another project's format this
  one is ours, and reading fields by a layout we have since changed is how a
  position ends up in the wrong place.

A tag field is parsed for its length and not judged there. A tag that cannot be
checked must never be mistaken for one that has been, so the parser leaves
`trusted` false and the receive path sets it, after checking the tag against
the household secret (see [Warnings your own nodes signed](#warnings-your-own-nodes-signed)).

**Every field is as small as it is for one reason.** A legacy advert gives 24
usable bytes once a flags element is present. The first version of the format
spent 23 of them on a positioned warning — it fit, with one byte to spare, and
left no room at all for a signature. Signed *and* positioned came to 27, which
would have needed BLE 5 extended advertising.

That is not a tolerable place to end up, and the reason is specific: the
classic ESP32 in both Cheap Yellow Displays is **BLE 4.2 and cannot *receive*
extended advertising**. Moving the format there would not merely stop those
boards transmitting — it would make them deaf to the mesh.

The alternative was to buy a Bluetooth SIG company identifier, which retires
the four magic bytes. That is **$1,250** for four bytes. So the fields were
made honest instead:

| field | was | now | why |
|---|---|---|---|
| node id | 4 | **2** | eight nodes in BLE range makes 16 bits ample |
| age | 2 | **1** | warnings expire at 300 s, so >255 described one already dropped |
| position | 4+4 | **3+3** | coarse was the stated preference anyway |

Twelve bytes bare, eighteen with a position, **twenty-two signed and
positioned** — two spare in a legacy advert, so every board here can hear a
signed warning that says where.

Positions go on the wire as degrees × 10⁷ divided by 256, in three signed
bytes: about 2.8 metres, against the eleven metres the four decimal places
shown to a person already imply. The divisor is a power of two, so the
arithmetic is exact both ways and there is no rounding decision to get wrong.

The version bumped to 2 when this changed. An unknown version is refused, so an
old node and a new one simply do not hear each other — the right failure, and
at the time it cost nothing, because no node transmitted then.

`/api/status` reports `peers: {nodes, warnings}` and the three point figures,
`points`, `trusted_points` and `stranger_points`. `nodes` counts distinct node
ids, and `warnings` the standing entries, so a node heard both signed and
unsigned is one node with two warnings. This is how a headless receive-only node
says whether it is hearing anything at all, and what it did about it.
