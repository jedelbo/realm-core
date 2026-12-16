Network protocol (version 1)
=============================


Example
-------

The following is an illustration of the protocol as it looks in two typical
cases. On the left, a new session is started ([BIND](#bind)) for a client side
Realm file that does not already contain a server allocated client file
identifier. In that case the client waits for an [IDENT](#ident-1) message from
the server before it can continue. On the right, a new session is started for a
Realm file where the client file identifier is already present, so the client
can send its [IDENT](#ident) message immediately after the [BIND](#bind) message.
In both cases, the client can send [UPLOAD](#upload) messages immediately after
it has sent the [IDENT](#ident) message, and the server can send
[DOWNLOAD](#download) messages immediately after it has received the
[IDENT](#ident) message.

           NEED CLIENT FILE IDENT                    HAVE CLIENT FILE IDENT

    Client                      Server         Client                      Server
      |  ----- HTTP REQUEST ---->  |             |  ----- HTTP REQUEST ---->  |
      |                            |             |                            |
      |  <---- HTTP RESPONSE ----  |             |  <---- HTTP RESPONSE ----  |
      |                            |             |                            |
      |  --------- BIND -------->  |             |  --------- BIND -------->  |
      |                            |             |                            |
      |  <------- IDENT ---------  |             |  -------- IDENT -------->  |
      |                            |             |                            |
      |  -------- IDENT -------->  |             |  ----.              .----  |
      |                            |             |      |              |      |
      |  ----.              .----  |             |      '--- UPLOAD ------->  |
      |      |              |      |             |                     |      |
      |      '--- UPLOAD ------->  |             |  <------ DOWNLOAD --'      |
      |                     |      |             |                            |
      |  <------ DOWNLOAD --'      |             |  <----- LOG_MESSAGE -----  |
      |                            |
      |  <----- LOG_MESSAGE -----  |

Since protocol version 15, a client whose Realm is empty first asks for a state
Realm ([STATE_REQUEST](#state_request)) between getting its client file
identifier and sending its [IDENT](#ident) message. It gets it in blocks
([STATE](#state)), starts from it, and then goes on as above, from the server
version of the state Realm:

    Client                      Server
      |  --------- BIND -------->  |
      |                            |
      |  <------- IDENT ---------  |
      |                            |
      |  ---- STATE_REQUEST ---->  |
      |                            |
      |  <------- STATE ---------  |  (block 0)
      |  <------- STATE ---------  |  (block 1)
      |            ...             |
      |  <------- STATE ---------  |  (last block)
      |                            |
      |  -------- IDENT -------->  |
      |                            |
      |  <------ DOWNLOAD -------  |


Client --> server
-----------------

### HTTP REQUEST

    GET /realm-sync/<url encoded realm path> HTTP/1.1
    Authorization: Realm-Access-Token version=1 token="<realm access token>"
    Connection: Upgrade
    Host: <host name>
    Sec-WebSocket-Key: <websocket key>
    Sec-WebSocket-Protocol: com.mongodb.realm-sync#<protocol version>
    Sec-WebSocket-Version: 13
    Upgrade: websocket

When the client opens a new connection (TCP or TLS), it must send a HTTP request
before it sends any other message. The client must wait for a
[HTTP RESPONSE](#http-response) message before it sends any other message.

The HTTP request must have the headers above, but it is allowed for the request
to have additional headers.

The HTTP request must also be a valid WebSocket client handshake.

The rules for the value of `Sec-WebSocket-Protocol` are more complex than shown.
The value is generally a comma separated list of tokens (see HTTP
specification). The client specifies a range of supported protocol versions by
adding `com.mongodb.realm-sync#<from>-<to>` to that list, or just
`com.mongodb.realm-sync#<from>` if `<from>` and `<to>` are equal. Clients are
allowed to add multiple overlapping or nonoverlapping ranges.

If at least one of the protocol versions requested by the client, is also
supported by the server, the server will choose one of those versions to be used
for the duration of the connection, and add `Sec-WebSocket-Protocol:
com.mongodb.realm-sync#<protocol version>` to the HTTP response, where
`<protocol version>` is the protocol version chosen by the server.

Note: Starting with the update to protocol version 8, the format of the
`Sec-Websocket-Protocol` has been updated to use `#` instead of `/` to separate
the protcol class name from the protocol version number.

Param: `<url encoded realm path>` is the url percent encoded Realm
       path.

Param: `<host name>` is the host name of the server.

Param: `<websocket key>` is a WebSocket Key as described in RFC 6455.

Param: `<realm access token>` is a signed user token as described in
the BIND message.

Param: `<realm path>` is the server path as described in doc/server_path.md


### BIND

    head  =  'bind'  <session ident>  <server path size>  <signed user token size>
                     <need client file ident>  <is subserver>
    body  =  <server path>  <signed user token>

The client sends a BIND message to start a new server side session. A session
binds a client side Realm file to a server side Realm.

If the client side Realm file already contains a server allocated client file
identifier (`<client file ident>`), the client must set `<need client file
ident>` to `0` (false), and then proceed to send an [IDENT](#ident) message to
inform the server of the identity of the client-side Realm file.

If the client side Realm file does not yet contain a server allocated client
file identifier, the client must set `<need client file ident>` to `1`
(true). This instructs the server to allocate a new file identifier, and send it
to the client in an [IDENT](#ident-1) message. When the client receives the
[IDENT](#ident-1) from the server, it must store the new file identifier
persistently in the client side Realm file, and then proceed to send an
[IDENT](#ident) message to the server. Next time the client wants to initiate
a synchronization session for this file, it can send the [IDENT](#ident) message
immediately after sending the BIND message.

Param: `<session ident>` is a session identifier generated by the client. A
session identifier is a non-zero positive integer strictly less than
2^63. Sessions are confined to a particular network connection, and the client
must ensure that different sessions confined to the same network connection use
different session identifiers.

Param: (`<server path size>`, `<server path>`) is a string specifying the
virtual path by which the server identifies the Realm. The syntax of the
server path is described in doc/server_path.md

Param: (`<signed user token size>`, `<signed user token>`) is a string that
consists of two concatenated base64 strings, separated by `:`. The first part is
a Base64-encoded JSON document describing the identity and rights of the user
(the user token). The second part is a Base64-encoded binary cryptographic
signature, verifying that the JSON part was issued by a trusted party. The full
token is generally obtained through a third-party (an admin server or other
holder of the private key).

Param: `<is subserver>` is an indication of whether the client acts as a
subserver in a star topology cluster. If the client acts as a subserver with
respect to the specified session, `<is subserver>` must be 1. Otherwise it must
be 0. The server might use this information for auditing / debugging
purposes. The server might place restrictions on which clients are allowed to
declare themselves as subservers. From the point of view of this protocol
specification, a client is allowed to behave as a subserver even though it does
not declare itself as a subserver. That includes the use of delegated client
file identifier allocation (see [ALLOC](#alloc) message). On the other hand,
a particular implementation of the server might choose to grant more rights
to subservers than to regular clients. The client is required to be consistent
in its specification of `<is subserver>`. That is, it is a violation of the
protocol if a client passes `1` in place of `<is subserver>` for a particular
client-side file at one time, and `0` at another time.

It is an error if a client sends a BIND message with a session identifier that
is currently in use by another session associated with the same network
connection. However, a session identifier used in session A may be reused for a
new session associated with the same network connection after the client
receives an [UNBOUND](#unbound) message for A.

The JSON document encoded in `<signed user token>` must be a JSON object
containing at least the following key/value pairs:

- `app_id`: A string indicating the ID of the app that "owns" this Realm file,
  e.g. `io.realm.Example`. The app ID must contain at least one period, where
  the part before the period is considered the "vendor" (`io.realm` in this
  example).
- `access`: An array of strings indicating the access rights of the user.
  Example: `["download", "upload"]`.
- `expires`: (optional) An integer representing the number of seconds since Jan
  1 00:00:00 UTC 1970 (UNIX epoch) according to the Gregorian calendar, and
  while not taking leap seconds into account. This agrees with the definition of
  UNIX time. For example, 1483257600 means Jan 1 00:00:00 PST 2017.
- `path`: (optional) A string specifying which Realm path this access token
  applies to.

FIXME: If `path` is not specified in the access token, the token allows some
level of access to all Realms on the server, but do the permissions specified in
`access` still apply, or will they be completely ignored in that case?


### IDENT

    head  =  'ident'  <session ident>
             <client file ident>  <client file ident salt>
             <download server version>  <download client version>
             <latest server version>  <latest server version salt>

    body  =  none

The client sends an IDENT message to inform the server about the identity of the
client-side Realm file associated with this session, and to inform the server
about the state of progress of synchronization. The identity consists of a
client file identifier (`<client file ident>`) and an associated salt (`<client
file ident salt>`), which the client must have already obtained, and stored
persistently in the client side Realm file before it sends this message. See the
description of the [BIND](#bind) message for information about the process by
which the client must obtain the client file identifier.

The main purpose of having the client send the client file identifier salt
(`<client file ident salt>`) to the server, is to allow the server to verify
that the associated file identifier (`<client file ident>`) was assigned to the
client, and thereby help prevent identity spoofing.

Param: `<download server version>` is the point in the server's history from
which the client want to resume the download process. This must be zero or a
server version reported to the client by the server. It is an error if it is
less than `<progress client version>` of the last [UPLOAD](#upload) message
that the client has sent to the server. It is also an error if it is greater
than `<server version>` of the last changeset in the last [DOWNLOAD](#download)
message received from the server.

Param: `<download client version>` is zero if `<download server version>` is
zero, otherwise it is the last client version integrated into the server-side
Realm in the snapshot referenced by `<download server version>`. This
information is conveyed to the client through [DOWNLOAD](#download) messages.

Param: `<latest server version>` and `<latest server version salt>` is supposed
to refer to the latest server version known to the client. The presence of the
salt allows the server to verify that its state has not regressed (such as due
to restore of backup) since the the client file was last bound. The client
should used the values passed to it in the last received [DOWNLOAD](#download)
message. If no [DOWNLOAD](#download) messages have been received, it must pass
zero for both the version and the salt.

All version numbers are non-negative integers strictly less than 2^63.

It is an error if the client specifies the same client file identifier for two
different sessions that overlap in time. More specifically, it is an error if
the client sends two IDENT messages with the same client file identifier in the
same network connection unless the second one is sent after the termination of
the session associated with the first one. For this purpose, the session is
considered terminated from the client's point of view when an [UNBIND](#unbind)
message has been sent, or an [UNBOUND](#unbound) message has been received from
the server, whichever comes first.

When the server receives an IDENT message, it will start to accept
[UPLOAD](#upload) message and it will start sending [DOWNLOAD](#download)
messages to the client, and continue to do so until an [UNBIND](#unbind) message
is received, or the connection is closed.

When the client has sent the IDENT message, it is allowed to begin sending
[UPLOAD](#upload) messages. It must send an [UPLOAD](#upload) message for every
non-empty changeset that was produced on the client after
`<latest client version>`, except those that were produced by integration of
downloaded changesets. The client must do this even if some of those changesets
were also uploaded during a previous session. The client is allowed to, but not
obligated to upload empty changesets. Within each session, changesets must be
uploaded in order of increasing client version. A client is not allowed to upload
a changeset multiple times in a single session.

In general, the client version specified in a [DOWNLOAD](#download) message will
be less than, or equal to the client version specified in the last changeset that
was uploaded and received by the server in this session. However, if some of the
uploaded changesets were also uploaded during a previous session, and are
already integrated into the server-side history, the client may receive a
[DOWNLOAD](#download) message specifying a client version that is greater than the
client version produced by the last uploaded changeset. In any such case, the
client is allowed to, but not obligated to skip uploading of changesets that
precede the specified client version.

When the client requests a new file identifier via the [BIND](#bind) message, it
is not allowed to send the IDENT message until it has received an [IDENT](#ident-1)
message from the server for that session. Clients are not allowed to send more than
one IDENT message per session.


### UNBIND

    head  =  'unbind'  <session ident>
    body  =  none

The client sends an UNBIND message when it wants to end a session.

After it has sent the UNBIND message, and until the session is revived (if
ever), the client is not allowed to send any messages carrying the same session
identifier.

The client is allowed to send the UNBIND messages before it has sent an
[IDENT](#ident) message for that session.

If the client receives a session specific [ERROR](#error) message, it is
supposed to respond with an UNBIND message as soon as it gets a chance, and
before sending any other message specific to that session.

The client is also allowed to end the session at other times by sending an
UNBIND message.

After the client has sent the UNBIND message, and if it has not already received
a session specific [ERROR](#error) message, it will eventually receive either
an [UNBOUND](#unbound), or a session specific [ERROR](#error) message for that
session, marking the ultimate end of that session. The client is allowed to ignore
any message it receives after it has sent the UNBIND message, unless it is the
terminating [UNBOUND](#unbound), or session specific [ERROR](#error) message.

The server will never send an [UNBOUND](#unbound) message without having first
received an UNBIND message for that session. Also, the server will never send both
an [UNBOUND](#unbound), and a session specific [ERROR](#error) message for the same
session (unless across session revivals).

From the point of view of the client, the *unbinding process* begins when the
client initiates the sending of the UNBIND message, and ends when the UNBIND
message has been sent and the client has received either an [UNBOUND](#unbound),
or a session specific [ERROR](#error) message. Note that if the UNBIND message is
sent in response to a session specific [ERROR](#error) message, then the unbinding
process ends as soon as the client has sent the UNBIND message.

After the unbinding process has ended, the client is allowed to revive the
session be sending another [BIND](#bind) message carrying the same session identifier,
however, if the unbinding was initiated by a session specific error, the client
should only do so, if there is reason to believe that the session specific
problem has been resolved.


### UPLOAD

    head  =  'upload'  <session ident>  <is body compressed>  <uncompressed body size>
             <compressed body size>  <progress client version>  <progress server version>
             <locked server version>

    body  =  [ <changeset entry> ... ]

    <changeset entry>  =  <client version>  <server version>  <origin timestamp>
                          <origin file ident>  <changeset size>  <changeset>


Param: `<is body compressed>` is 0 or 1. It is 0 if the body in uncompressed,
and 1 if the body is compressed. The compression is zlib deflate().

Param: `<uncompressed body size>` is the size of the uncompressed body, and
`<compressed body size>` is the size of the compressed body. If `<is body
compressed>` is 0, the message body has size `<uncompressed body size>` and
`<compressed body size>` is set to 0. If `<is body compressed>` is 1, the
message body has size `<compressed body size>`.

Param: `<progress client version>` is the position reached by the client in the
client-side history while searching for changesets to be uploaded. It must be
greater than, or equal to `<client version>` of all changesets included in the
UPLOAD message. It must be strictly less than the versions produced by all the
changesets that are not upload skippable, and have not been uploaded yet in this
session. An upload skippable changeset is one that either has nonlocal origin,
or is empty. `<progress client version>` must never decrease from one UPLOAD
message to the next throughout a session.

Param: `<progress server version>` is the last server version integrated into
the client-side Realm in the snapshot referenced by `<progress client version>`.

Param: `<locked server version>` is the highest server version that is less
than, or equal to the base version of the first changeset in the server-side
history that the client requires is retained for future use (recovery). It must
be less than, or equal to `<latest server version>` of the most recently
received [DOWNLOAD](#download) message. It must never decrease from one UPLOAD
message to the next throughout the lifetime of the cliet-side file. Note that
`<progress server version>` introduces a similar requirement of retention of a
part of the server-side history. Collectively, the server is required to retain
all changesets in the main history (not the reciprocal history) producing versions
greater than M, where M is the smaller of `<progress server version>` and
`<locked server version>`.

The body of the UPLOAD message contains one or more changesets. Within a single
session, a client is required to send a changeset at most once, and it must send
changesets in order of increasing client version.

Param: `<client version>` is the client version produced by the changeset
carried in this message.

Param: `<server version>` is a server version reported by the server to the
client via a [DOWNLOAD](#upload) message, or zero. Further more, it must be
greater than or equal to the server version produced by every downloaded changeset
that was integrated into client-side Realm before `<client version>`, and it must be
strictly less than the server version produced by every downloaded changeset
that was not integrated into the client-side Realm before `<client version>`. In
general, the client should specify the latest server version that satisfies
these criteria.

Param: `<timestamp>` is the point in time where these changes were produced by
the client, such as when a transaction is committed, measured as the number of
milliseconds since 2015-01-01T00:00:00Z, not including leap seconds. The client
is allowed to trust its own real-time clock as a source of this information,
even if that clock is badly synchronized. FIXME: This needs to be made more
precise, especially with respect to the *temporal consistency fix*.

Param: `<origin file ident>` must either be zero, to indicate a changeset of
local origin, or one of the file identifiers allocated for subordinate clients
via an ALLOC message. A changeset of local origin means, a changeset introduced
by the connected client, and not one that was produced due to integration of a
changeset received from a subordinate client.

The client is not allowed to send UPLOAD messages before it has sent an
[IDENT](#ident) message for that session.


### TRANSACT

    head  =  'transact'  <session ident>  <client version>  <server version>  <changeset size>
    body  =  <changeset>

To perform a serialized transaction, the client must first produce a changeset
using a local transaction but without committing that transaction (the server
makes the final judgement on whenther it can be applied). The client then sends
that changeset to the server in a TRANSACT request message.

Param: `<client version>` is the client-side synchronization version on which
the specified changeset is based.

Param: `<server version>` is the last server-side synchronization version that
was integrated by the client at `<client version>`.

All uploaded changesets that precede `<client version>` (produced a version less
than, or equal to `<client version>`) must be uploaded (via [UPLOAD](#upload)
messages) prior to sending a particular TRANSACT request message. Likewise, all
uploaded changesets that succeed `<client version>` (produced a version greater
than `<client version>`) must be uploaded after sending that TRANSACT message.

After sending a TRANSACT request message for a particular session, the client
must be prepared to receive a [TRANSACT](#transact-1) response message from the
server for that session.

It is a violation of the protocol if the client sends a second TRANSACT request
message for a session before receiving the response to the first request. On the
other hand, two requests made on belaf of two different sessions can overlap.

It is a violation of the protocol if the client sends a TRANSACT request message
for a session before it has sent the [IDENT](#ident) message for that session, or
after it has sent the [UNBIND](#unbind) message for that session. Also, the client
is required to act as if it never sends a TRANSACT request message for a session
after receiving a session specific [ERROR](#error) message for that session.


### MARK

    head  =  'mark'  <session ident>  <request ident>
    body  =  none

The client sends a MARK message to the server when it wants to be notified about
temporary completion of the download process. When the server receives a MARK
message, it will send back a [MARK](#mark-1) response message (containing the
same request identifier) when it has sent [DOWNLOAD](#download) messages for all
changesets in the server side history. When the client receives the [MARK](#mark-1)
response message, it knows that it has downloaded all changesets that were present
in the server side history at the time it sent the MARK request. It may have
downloaded more, but it has at least downloaded those.

Param: `<request ident>` is a client assigned nonzero positive integer less than
or equal to 2^63. The server will copy this identifier into the [MARK](#mark-1)
response message.

The client is not allowed to send MARK messages before it has sent an
[IDENT](#ident) message for that session.


### ALLOC

    head  =  'alloc'  <session ident>

The client sends an ALLOC message when it wants to allocate a new file
identifier on behalf of a subordinate client. In particular, a 2nd tier node in
a star topology server cluster, which acts as a client of the root node, will
send an ALLOC message to the root node when it needs to allocate a file
identifier for a connected client.

The server will eventually send back an [ALLOC](#alloc-1) response message
containing the allocated file identifier.

The client is not allowed to send additional ALLOC messages while waiting for an
ALLOC response message. This is to avoid excessive loss of identifier space on
abrupt disconnections.

All ALLOC messages must be sent after the [IDENT](#ident) message has been sent.


### STATE_REQUEST

    head  =  'state_request'  <session ident>
             <resume server version>  <resume server version salt>
             <resume block index>
             <min file format version>  <max file format version>

    body  =  none

Since protocol version 15. A STATE_REQUEST message asks the server for a state
Realm: a copy of the server-side Realm at some server version, which a new
client can start from instead of downloading the history from the start. The
server answers with one or more [STATE](#state) messages. A client sends it
when its Realm is empty: it has never downloaded anything, and its local
changes, if any, only add tables and columns, as when an application opens a
Realm with its schema.

The client sends the STATE_REQUEST message after the [BIND](#bind) message,
once it has a client file identifier (from an [IDENT](#ident-1) message of the
server if it had none), and before it sends its [IDENT](#ident) message. It
sends at most one per session. After the last [STATE](#state) message of the
answer, the client goes on with its [IDENT](#ident) message, with the download
progress that it now has.

Param: `<session ident>` is the session identifier. STATE_REQUEST messages
belong to a session.

Param: (`<resume server version>`, `<resume server version salt>`) is the
salted server version of a state Realm that the client downloaded part of, and
`<resume block index>` is the index of the first block that it does not have.
All three are zero when there is nothing to resume. The client keeps a partly
downloaded state Realm across reconnects, but not across restarts. The server
resumes the download if its newest state Realm is that one, and otherwise sends
its newest state Realm from block 0. It may also send it from block 0 when it
is that one, as when it has made it again, after failing to read it, and the
bytes may differ. A client that gets block 0 of what it was downloading starts
over.

Param: `<min file format version>` and `<max file format version>` specify the
range of Realm file format versions that the client can open as they are. They
are read as 32-bit signed integers, so a message with a value that is not one
is malformed. A `<max file format version>` that is less than `<min file format
version>` counts as equal to it. If the server has no state Realm in that range,
as for any range of negative values, it behaves as if it had none.

When the server has no state Realm, and its history goes back to the start, it
answers with a single [STATE](#state) message that has a server version of
zero, and the client downloads the history as usual. When the history no longer
goes back to the start, the server waits for a state Realm before it answers.
If it has one that the client cannot open, it ends the session with the
`unsupported_session_feature` error.


### CLIENT_VERSION_REQUEST

    head  =  'client_version_request'  <session_ident>
             <client file ident>  <client file ident salt>

A CLIENT_VERSION_REQUEST is sent by a session at any time between [BIND](#bind)
and [UNBIND](#unbind).
The message is a request for a client version whose value is sent in the
[CLIENT_VERSION](#clientversion) message. The requested client version is
the client version of the latest integrated changeset originating from the
client with the supplied client file ident and salt. If the server does not
recognize the client file ident or salt, the returned client version is 0.

The request is general and the server does not care how the result is used.
Typically, this message is used in a client reset. The resetting client needs
to know how many of its own changesets that are already known by the server.
Later changesets, still kept by the client, will then be used to recover
local changes in the client reset.

### PING

    head  =  <timestamp>  <rtt>
    body  =  none

The client must send PING messages to the server at a regular interval. The
server is allowed to use the absence of PING messages from a client as an
indication of a "dead" connection. For that reason, the client is obliged to
send out PING messages at a minimum frequency of one PING message every 10
minutes. If the server sees no PING message from a client for more than 10
minutes, plus a margin, it is allowed to consider the connection dead. The size
of the margin is up to the server, but could, for example, be 20 minutes.

For each received PING message, the server will respond with a [PONG](#pong)
message. The [PONG](#pong) messages will allow the client to meassure round-trip
times, and to detect dead connections.

After sending a PING message, the client is not allowed to send another PING
message until after it has received the [PONG](#pong) message for the first
PING message.

Param: `<timestamp>` is the time at which the client sends the PING message,
meassured in milliseconds since some epoch chosen by the client (the client
should use a monotonic clock to obtain this timestamp). The server copies this
timestamp into the corresponding [PONG](#pong) response message, and makes no
other use of it. The value must be a nonnegative integer strictly less than 2^63.

Param: `<rtt>` is the round trip-time, in milliseconds, based on the previously
sent PING message, or zero if this is the first PING message sent over the
network connection. The server may need these for statistics purposes. The value
must be a nonnegative integer strictly less than 2^63.


### JSON_ERROR

    head  =  'json_error' <error_code> <message size> <session ident>
    body  =  <message>

Introduced in protocol version 7.
When the client encounters an error that appears to be caused by the connected server,
it will send an [JSON_ERROR](#json_error)  message to the server.

The body of the message will be in JSON format with the following keys currently supported:
    - `message` is a detailed description of the error.
The connection to the server is closed immediately after the [JSON_ERROR](#json_error) message is sent.



Server --> client
-----------------

### HTTP RESPONSE

    HTTP/1.1 101 Switching Protocols
    Connection: Upgrade
    Sec-WebSocket-Accept: <websocket accept>
    Sec-WebSocket-Protocol: com.mongodb.realm-sync#<protocol version>
    Upgrade: websocket

HTTP RESPONSE is sent in response to a [HTTP REQUEST](#http-request) received from the client.

The server sends a 101 switching protocols HTTP response back to the client if
the server accepts the request to start a Realm Sync connection with the client.

Param: `<websocket accept>` is a WebSocket Accept as described in RFC 6455.


### IDENT

    head  =  'ident'  <session ident>  <client file ident>  <client file ident salt>
    body  =  none

The server sends an IDENT message to the client in response to a [BIND](#bind)
message where `<need client file ident>` is `1` (true).

Param: `<client file ident>` is a server assigned file identifier. A file
identifier is a nonzero positive integer strictly less than 2^63. The server
guarantees that all identifiers generated on behalf of a particular server file
are unique with respect to each other. The server is free to generate identical
identifiers for two client files if they are associated with different server
files.

Param: `<client file ident salt>` is a server-assigned cryptic (hard to guess)
nonzero positive integer strictly less than 2^63. The client must store this
salt persistently along with the associated client file identifier (`<client
file ident>`) and present it to the server when initiating future
synchronization sessions (see the client -> server [IDENT](#ident) message).


### ALLOC

    head  =  'alloc'  <session ident>  <client file ident>
    body  =  none

The server sends an ALLOC message to the client in response to an [ALLOC](#alloc)
message sent by the client to the server.

Param: `<client file ident>` is a server assigned file identifier. This
identifier is allocated from the same pool of identifiers as the one sent by the
server in an [IDENT](#ident-1) message, so also in this case, it is a nonzero
positive integer strictly less than 2^63, and it is unique with respect to all
other file identifiers generated by the server on behalf of a particular server-side
file.


### DOWNLOAD

    head  =  'download'  <session ident>
             <download server version>  <download client version>
             <latest server version>  <latest server version salt>
             <upload client version>  <upload server version>
             <downloadable bytes>  <is body compressed>
             <uncompressed body size>  <compressed body size>

    body  =  [ <changeset entry> ... ]

    <changeset entry>  =  <server version>  <client version>  <origin timestamp>
                          <origin file ident>  <original changeset size>
                          <changeset size>  <changeset>

The DOWNLOAD message sends 0 or more changesets from the server to the client.
A client only receives non-empty changesets that originated from other clients.

The server must send DOWNLOAD message in chronological order, that is, in the
order that the changesets occur in the server-side history.

The client must integrate changesets received via DOWNLOAD messages in
chronological order, that is, in the order they are received from the server.

The changesets in a single DOWNLOAD message are ordered with the oldest
changeset first.

Param: `<download server version>` is the position in the servers history that
was reached while scanning for changesets to be downloaded. The changesets
contained in this DOWNLOAD message are precisely those that were found in the
range of the servers history lying between `<download server version>` of the
previous and the current DOWNLOAD message. If the client succeeds in integrating
the changesets carried in this DOWNLOAD message, and loses conection to the
server before receiving another DOWNLOAD message, it must ask the server to
resume the download process from `<download server version>` during the next
synchronization session.

Param: `<download client version>` is the client version produced by the last
changeset that was uploaded to, and integrated by the server prior to `<download
server version>`, or zero if no such changeset exists.

Param: `<latest server version>` is the server version produced by the latest
changeset in the server's history at the time the DOWNLOAD message was
generated. The client must persist this value, and present it to the server when
initiating future synchronization sessions (see the client -> server
[IDENT](#ident) message). The latest changeset in the server's history is not
necessarily sent in this DOWNLOAD message. The client can use `<latest server
version>` to estimate progress of the download process.

Param: `<latest server version salt>` is a server-assigned cryptic (hard to
guess) integer value associated with the server version that is specified by
`<latest server version>`. The client must persist this value along with the
corresponding server version, and present it to the server when initiating
future synchronization sessions (see the client -> server [IDENT](#ident)
message). The value is a nonzero positive integer strictly less than 2^63.

Param: `<upload client version>` is the client version produced by the last
changeset that was uploaded to, and integrated by the server, or zero if no such
changeset exists. If the client loses connection to the server, it must resume
the upload process from `<upload client version>` during the next
synchronization session. The client must be prepared for `<upload client
version>` of a received DOWNLOAD message to be greater than `<client version>`
of the last changeset uploaded by the client in this synchronization session
(see the [UPLOAD](#upload) message). This can happen if later changesets were
uploaded to, and integrated by the server during an earlier synchronization
session, but the client never received acknowledgment of those integrations.
When this happens, the client is allowed to advance its upload cursor to the
position specified by `<upload client version>`.

Param: `<upload server version>` is the value of `<server_version>` as it was
specified by the client when it uploaded the changeset that produced `<upload
client version>` on the client (see the [UPLOAD](#upload) message), or zero
if `<upload client version>` is zero. Therefore, `<upload server version>` is
generally the server version produced by the last changeset that was downloaded
and integrated by the client prior to `<upload client version>`.

Param: `<downloadable bytes>` is an estimate of the number of bytes that remain
to be downloaded after the current download message. `downloadable_bytes` can
both increase and decrease from one DOWNLOAD message to the next.
`downloadable_bytes` is an estimate, and there are no guarantees that the sum of
all downloaded changesets will add up to the initial value of
`downloadable_bytes`.  If `downloadable_bytes` is zero, it is guaranteed that
there were no more downloadable changesets at the time of sending the current
DOWNLOAD message.

Param: `<is body compressed>` is 0 or 1. It is 0 if the body in uncompressed,
and 1 if the body is compressed. The compression is zlib deflate().

Param: `<uncompressed body size>` is the size of the uncompressed body, and
`<compressed body size>` is the size of the compressed body. If `<is body
compressed>` is 0, the message body has size `<uncompressed body size>` and
`<compressed body size>` is set to 0. If `<is body compressed>` is 1, the
message body has size `<compressed body size>`.

Param `<changeset entry>` is a changeset and some associated information.  The
associated information is described in the next four paragraphs.

Param `<server version>` is the server version of the changeset. Must be
non-zero.

Param: `<client version>` is the latest client version such that all preceding
changesets in the client-side history have been integrated into the server-side
Realm prior to `<server version>`, or zero if no changesets from the bound
client-side Realm have been integrated prior to `<server version>`.

Param: `<origin timestamp>` is the point in time where these changes originated,
on the client that generated the changes, measured as the number of milliseconds
since 2015-01-01T00:00:00Z, not including leap seconds. A timestamp value must
always be strictly less than 2^63 (giving a range of several hundred million
years).

Param: `<origin file ident>` is the identifier of the file in the context of
which the original (untransformed) changeset was produced. This will never be
the file identifier of the connected client (i.e., it will never be `<client
file ident>` as sent by the connected client in the [IDENT](#ident) message),
nor will it ever be any of the file identifiers allocated by the connected
client on behalf of its subordinate clients via [ALLOC](#alloc) messages.
The value is always a nonzero positive integer strictly less than 2^63.

Param: `<original changeset size>` is the changeset size prior to log
compaction. Since log compaction is a process that affects a changeset depending
on which other changesets were included in the same DOWNLOAD message, download
progress is tracked using sizes prior to log compaction, which means that
clients must use this number to calculate progress, even though the actual
changeset is smaller.


### TRANSACT

    head  =  'transact'  <session ident>  <status>  <server version>  <server version salt>
             <origin timestamp>  <origin file ident>  <substitutions size>
    body  =  <substitutions>

The server sends a TRANSACT response message to the client to inform it about
the outcome of an attempt to perform a serialized transaction.

For a particular session, the server is required to send precisely one TRANSACT
response message for each [TRANSACT](#transact) request message that it receives.

Param: `<status>` indicates the final status of the attempt at performing the
serialized transaction. A value of 1 means that the transaction was accepted and
successful. A value of 2 means that it was rejected because the servers history
contained causally unrelated changes. The client should try again later. A value
of 3 means that the server did not support serialized transactions at all, or on
the targeted Realm in particular. No other values are allowed.

Param: `<server version>` is the synchronization version produced by the
application of the changeset that was provided by the client in the
[TRANSACT](#transact) request message, or zero if `<status>` is different from 1.

Param: `<server version salt>` is the server-assigned salt associated with
`<server version>`.

Param: `<origin timestamp` is the timestamp that the server assigned to the
changeset of the serialized transaction as it was applied.

Param: `<origin file ident>` is the file identifier representing the server's
Realm file.

Param: `<substitutions size>` is the size in bytes of the body of the TRANSACT
response message.

The body of a TRANSACT response message contains a number of object identifier
substitutions. There will be one substitution for every object creation in the
changeset that was provided by the client in the [TRANSACT](#transact) request
message. This set of substitutions is encoded as follows:

    <substitutions>          =  [<class entry>...]
    <class entry>            =  <class name reference>  <num substitutions>  <substitution>...
    <class name reference>   =  <integer>
    <num substitutions>      =  <integer>
    <substitution>           =  <old object identifier>  <new object identifier>
    <old object identifier>  =  <object identifier>
    <new object identifier>  =  <object identifier>
    <object identifier>      =  <high order bits>  <low order bits>
    <high order bits>        =  <integer>
    <low order bits>         =  <integer>

Here, `<class name reference>` is a reference to the string in the client
provided changeset that is the name of a particular class (table).

And, `<num substitutions>` is the number of substitutions that follow, and are
part of the same surrounding `<class entry>`.

And, `<integer>` is a 64-bit integer encoded in the same way as integers are
encoded in changesets.

Note that in the grammer above, `X...` means a sequence of one or more `X`es,
`[X]` means optionally `X`, and in `<x> <y>` there are no bytes separating `<x>`
and `<y>`.


### MARK

    head  =  'mark'  <session ident>  <request ident>
    body  =  none

See the description of the [MARK](#mark) request message sent from a client to
the server.

Param: `<request ident>` A copy of the request identifier sent in a [MARK](#mark)
request message from the client.


### UNBOUND

    head  =  'unbound'  <session ident>
    body  =  none

When the server receives an [UNBIND](#unbind) message for a particular session,
and it has not already sent a session specific [ERROR](#error) message for that
session, it responds by sending an UNBOUND message. After the server has sent the
UNBOUND message, and before the session is revived (if ever), the server promises
to not send any further messages addressed to this session.


### STATE

    head  =  'state'  <session ident>  <server version>  <server version salt>
             <block index>  <num blocks>  <block size>  <realm size>
             <file format version>  <body size>

    body  =  <zlib deflated block>

Since protocol version 15. The server sends a state Realm to the client as a
series of STATE messages, one block in each, in response to a
[STATE_REQUEST](#state_request) message. The server makes state Realms in the
background, of the server-side Realm as it is at some server version, and
keeps the newest one. It makes none when it encrypts its Realm files.

Param: `<session ident>` is the session identifier. STATE messages belong to a
session.

Param: (`<server version>`, `<server version salt>`) is the salted server
version of the state Realm. A server version of zero means that the server has
no state Realm for the client: all the other parameters are then zero, the body
is empty, and the client goes on to download the history from the start.

Param: `<block index>` is the index of the block in the body. The server sends
the blocks in order, starting from 0 or from the `<resume block index>` of the
[STATE_REQUEST](#state_request) message. `<num blocks>` is the number of
blocks in the state Realm. The last STATE message of the answer is the one
whose `<block index>` is `<num blocks>` minus one.

Param: `<block size>` is the uncompressed size of each block but the last one,
and `<realm size>` is the size of the Realm file. Block `i` is the part of the
Realm file from offset `i * <block size>`, and the last block holds the rest.
The client can use these values for progress.

Param: `<file format version>` is the file format version of the Realm file.

Param: `<body size>` is the size of the body, which is the block, deflated by
zlib.

The client writes the blocks to a temporary file next to its Realm, encrypted
if its Realm is. When it has all of them, it replaces the contents of its Realm
with the state Realm, in one write transaction, and takes the download progress
to be `<server version>`. It keeps the tables and columns of its own that the
state Realm does not have, and uploads the changesets that added them. If the
two schemas do not agree, the client reports a schema mismatch and stops, as it
would when it downloaded the history. If the application has written to the
Realm in the meantime, the client goes on without the state Realm and downloads
the history from the start, which ends in a client reset if the server has
trimmed its history. If anything else fails on the client, it drops what it has
downloaded, and tries again later with a new [STATE_REQUEST](#state_request). If the client sees blocks of another
state Realm than the one it has part of, starting at block 0, it drops the part
it has.


### CLIENT_VERSION

    head = 'client_version' <client version>

The CLIENT_VERSION message returns a client version in response to the
[CLIENT_VERSION_REQUEST](#clientversionrequest) message. See the description
of the [CLIENT_VERSION_REQUEST](#clientversionrequest) message for the definition
of the client version.

The CLIENT_VERSION is sent as soon as possible after
receiving the [CLIENT_VERSION_REQUEST](#clientversionrequest) message. If more
than one [CLIENT_VERSION_REQUEST](#clientversionrequest) message arrives before
sending the CLIENT_VERSION response, the parameters from the latest request will
be used.


### ERROR

    head  =  'error'  <error_code>  <message size>  <try again>  <session ident>
    body  =  <message>

When the server encounters an error that appears to be caused by the connected
client, it will send an ERROR message to that client.

The ERROR message takes one of two forms corresponding to whether it is session
specific or not. An ERROR message is session specific when, and only when
`<session ident>` is nonzero.

Session specific ERROR messages contain error codes in the range 200
to 299. ERROR messages, that are not session specific, contain error codes in
the range 100 to 199.

When the client receives a session specific ERROR message, it must respond by
sending an [UNBIND](#unbind) message back to the server carrying the same session
identifier. After the client has sent the [UNBIND](#unbind) message, it is not
allowed to send any message, other than [BIND](#bind), carrying the same session
identifier.
After having sent the [UNBIND](#unbind) message, the client is allowed to "revive"
the session by sending another [BIND](#bind) message carrying the same session
identifier, but it should only do so, if there is reason to believe that the
session specific problem has been resolved.

When the client receives an ERROR message that is not session specific, it must
close the connection.

After the server has sent a session specific ERROR message, and until the
session is revised (if ever) the server promises to not send any other message
carrying the same session identifier.

After the server has sent an ERROR message, that is not session specific, it
will shut down the sending side of the connection.

Param: `<error_code>` is a numeric code indicating the servers reason to close
the connection. See below for a table of defined [error codes](#error-codes).

Param: (`<message_size`, `message`) An optional human readable description of
the error (UTF-8).

Param: `<try again>` is a recommendation to the client about the reconnect
policy. It is `0` if the client should **not** try to reestablish the connection
later. Otherwise it is `1`.

Param: When `<session ident>` is nonzero, this error is specific to that
session.

### JSON_ERROR

    head  =  'json_error' <error_code> <message size> <session ident>
    body  =  <message>

Introduced in protocol version 4.
When the server encounters an error that appears to be caused by the connected client,
it will send an [JSON_ERROR](#json_error)  message to that client. Note that this error
is different from a typical error in that the body of the error will be in JSON.

The parameters `<error_code>`, `<session_ident>` and `<message_size>` have the same
meaning as with the [ERROR](#error) message.

The body of the message will be in JSON format with the following keys currently supported:
    - `isRecoveryModeEnabled` is a boolean representing whether or not to use full recovery
       mode when a client reset is hit.
    - `message` is a detailed description of the error.
    - `logURL` is a string indicating the URL of associated server logs. Previously this had
      been appended to the message by the server, but it is broken out here for flexibility.
    - `tryAgain` is boolean indicating the fatality of the error and is identical to the
      <try again> field in the ERROR message header.
    - `shouldClientReset` is a boolean indicating if the error requires a client reset.
    - `action` is a string indicating the action the client should take as result of the
      error.
    - `lastIntegratedClientVersion` (protocol version 15) is sent with error 222 (client
      file has expired). It is the upload progress of the client file that the server has
      recorded: the client version up to which it has integrated the changes of the
      client, or 0 if it has integrated none. It may be later than the client version of
      the last changeset, as a client also reports progress past versions that have
      nothing to upload. The server may have integrated changesets whose acknowledgement (in a
      [DOWNLOAD](#download) message) never reached the client, and the latest state of the
      server, from which the client starts again in a client reset, includes them. So the
      client records this as its upload progress before the reset, and the reset then
      recovers only the local changes after it. A value that is not past the client's
      upload progress, or that is beyond its history, is ignored.

If a client received an [JSON_ERROR](#json_error) message, it must send an [UNBIND](#unbind)
and no other messages back.

### PONG

    head  =  <timestamp>
    body  =  none

The server sends a PONG message in response to each received [PING](#ping)
message.

Param: `<timestamp>` is a copy of the timestamp carried by the corresponding
[PING](#ping) message.

### LOG_MESSAGE

    head = 'log_message' <session ident> <message size>
    body = <message>

The log message is a debug message sent by the server that can be received asynchronously at
any time after the websocket ACCEPT response and prints a message from the server in the
client debug logs. The level value in the message JSON data indicates the "severity" of the
message and translates to the debug log level for which this message will be printed in the
client debug log.

Param: `<session ident>` is an integer value that specifies which session should print this
log message. This value can be `0` if the log message applies to the connection.

The body of the message is required and will be in JSON format with the following keys
currently supported:
    - `co_id` is a string value that provides the appservices request/connection id for the
      connection that is sending the log message. This value is optional, but cannot be empty.
      The client debug log will output the appservices request id when first received and in
      every subsequent server log message output.
    - `level` is a string value that indicates the debug log level for outputting the log
      message by the client. Valid values are: `fatal`, `error`, `warn`, `info`, `detail`,
      `debug`, and `trace`. This value is optional and will default to `debug` if empty or not
      provided.
    - `msg` is a string value containing the server log message to be output in the client
      debug log. This value is optional and nothing will be added to the client debug log if
      empty or not provided.

NOTE: The `co_id` value replaces the `X-Appservices-Request-Id` value included in the
websocket ACCEPT response HTTP headers, which is used to display the appservices request id
in the debug log for correlating the client connection to the connection in the server logs.

Flexible sync
-------------

A client asks for flexible sync, rather than partition-based sync, by the
protocol it gives in the HTTP request: `com.mongodb.realm-query-sync#<from>-<to>`
instead of `com.mongodb.realm-sync#<from>-<to>`. The server answers with the
same, and the whole connection is then for flexible sync. A request that asks
for both is refused, as is flexible sync before protocol version 12.

A flexible sync session syncs with a server-side Realm as a partition-based
session does, and the two can sync with the same one. What the client gets of
it is chosen by its subscription set, which it identifies by a query version
that increases with each new set. Each set is a JSON object that maps class
names to the queries for that class, in one string:

    {"Person": "(age > 20) OR (name == \"Joe\")", "Dog": "(TRUEPREDICATE)"}

Whether an object matches must depend on the object alone, so that the
server can tell, from the changes to an object, whether it starts or stops
matching. A query may read the properties of the object and of its embedded
objects, but not a link to another object (not even to compare it with null,
or to count the links in a list), nor backlinks. SUBQUERY, SORT, DISTINCT,
LIMIT, arguments, objects as constants, and queries of embedded or asymmetric
classes, or of classes without a primary key, are not supported either. The
server refuses a subscription set with any of these.

The server filters the downloads by the queries. It keeps nothing about the
objects that a client has: the client has the objects that match its active
subscription set, as they were at its download progress, and the server can
tell which they are. For each object that the changesets of a download touch,
the server does one of these:

 - It forwards the object's instructions, if the client has the object, and
   is to keep it.
 - It drops them, if the client neither has the object, nor is to have it.
 - It sends the object's state at the end of the download: a CreateObject
   instruction followed by one for each property, with each list, set and
   dictionary cleared and filled. That replaces what the client has. The
   server does this when the client is to have the object, but it cannot
   tell whether the client has it, as it was created, erased, or changed in
   a property that the query reads.
 - It sends an EraseObject instruction, if the client is not to have the
   object, but may have it.

Schema instructions are always forwarded. The states and EraseObject
instructions come last in the download, in a changeset of the server (origin
file identifier 1) at the server version where the download ends. When the
subscription set changes, its bootstrap also sends the state of the objects
that start matching, and erases those that stop matching. A link to an object
that the client does not have points to a tombstone on the client.

The queries choose what a client gets. They do not limit what it may get:
anyone who may access a Realm may subscribe to all of it.

The messages differ from those of partition-based sync as follows.

BIND: `<server path>` is a JSON object, of at most 4096 bytes, in which the
string `path` is the server path. The client also sends `sessionReason` and
`schemaVersion`, which the server ignores.

IDENT (client to server): two more parameters after `<latest server version
salt>`, and a body, which is the client's active subscription set, the one
that its Realm reflects:

    head  =  'ident'  ...  <latest server version salt>
                      <query version>  <query body size>
    body  =  <query body>

A client that has downloaded nothing (`<scan server version>` 0) has
completed no subscription set, and sends the zeroth one, which has no
queries. The server answers with a bootstrap of the subscription set of the
IDENT message, as for a QUERY message, from no queries, and the client
completes the subscription set with it.

STATE_REQUEST: Not allowed. A state Realm has all of the server-side Realm.

UPLOAD: A flexible sync client only downloads. Its changesets may change the
schema (AddTable, EraseTable, AddColumn and EraseColumn), but nothing else:
the filter does not take the client's own changes into account, so they could
leave it with objects that do not match its queries, or without objects that
do. The server refuses a changeset with other instructions, and nothing of it
reaches the server-side Realm. The [ERROR](#error) message has error code 230
(write not allowed), and asks for a client reset in which the client
discards its changes (the action `ClientResetNoRecovery`).

DOWNLOAD: `<downloadable bytes>` is replaced by three parameters:

    head  =  'download'  ...  <upload server version>
             <query version>  <batch state>  <progress estimate>
             <is body compressed>  ...

`<query version>` is that of the subscription set that the message is for.
`<progress estimate>` is how much of the download is done, from 0 to 1.

A download that fits in one DOWNLOAD message has `<batch state>` 2 (steady
state), and `<query version>` is that of the active subscription set. One that
does not is sent as a batch, as a bootstrap is (see QUERY), for the active
subscription set: each DOWNLOAD message has `<batch state>` 0 (more to come),
but the last, which has 1 (last in batch). The client integrates the batch
when it gets the last one, as the state of objects comes last. The server
makes all the messages of a download from the same snapshot of the Realm.

### QUERY

    head  =  'query'  <session ident>  <query version>  <query body size>
    body  =  <query body>

The client sends a QUERY message for each new subscription set, after the
IDENT message, in order of query version. The server answers each one with a
bootstrap: one or more DOWNLOAD messages for the new query version, each with
`<batch state>` 0 (more to come), but the last, which has 1 (last in batch).
The client stores them, and integrates them all at once when it gets the
last one, after which the new subscription set is the active one. A bootstrap
that has nothing to download is a single DOWNLOAD message without changesets.

The server answers QUERY messages one at a time, in order, and sends no
[MARK](#mark-1) message while a bootstrap is due. It takes up a subscription
set once it has integrated the changesets that the client had uploaded when
it sent the QUERY message, as they may create the classes that the queries
are for.

If the session ends before the last DOWNLOAD message of a bootstrap, or of
another batch, the client discards those it got. In the next session, the
server sends the download again, from the download progress in the IDENT
message.

### QUERY_ERROR

    head  =  'query_error'  <error code>  <message size>  <session ident>
             <query version>
    body  =  <message>

The server refused the subscription set of a QUERY message. It sends no
bootstrap for it, and the session goes on. A refused subscription set in an
IDENT message is a session error (226) instead.


Error codes
-----------

The list of errors passed in [ERROR](#error) messages.

### Connection level and protocol errors

| Code | Description
|------|------------------------------------------------------------------
| 100  | Connection closed (no error)
| 101  | Other connection level error
| 102  | Unknown type of input message
| 103  | Bad syntax in input message head
| 104  | Limits exceeded in input message
| 105  | Wrong protocol version (CLIENT)
| 106  | Bad session identifier in input message
| 107  | Overlapping reuse of session identifier (BIND)
| 108  | Client file bound in other session (IDENT)
| 109  | Bad input message order
| 110  | Error in decompression (UPLOAD)
| 111  | Bad syntax in a changeset header (UPLOAD)
| 112  | Bad size specified in changeset header (UPLOAD)
| 113  | Connected with wrong wire protocol - should switch to FLX sync
| 114  | Connected with wrong wire protocol - should switch to PBS

### Session level errors

| Code | Description
|------|------------------------------------------------------------------
| 200  | Session closed (no error)
| 201  | Other session level error
| 202  | Access token expired
| 203  | Bad user authentication (BIND)
| 204  | Illegal Realm path (BIND)
| 205  | No such Realm (BIND)
| 206  | Permission denied (BIND)
| 207  | Bad server file identifier (IDENT) (obsolete)
| 208  | Bad client file identifier (IDENT)
| 209  | Bad server version (IDENT, UPLOAD)
| 210  | Bad client version (IDENT, UPLOAD)
| 211  | Diverging histories (IDENT)
| 212  | Bad changeset (UPLOAD)
| 213  | Disabled session (BIND, IDENT, UPLOAD, MARK)
| 214  | Partial sync disabled (BIND)
| 215  | Unsupported session-level feature
| 216  | Bad origin file identifier (UPLOAD)
| 217  | Synchronization no longer possible for client-side file
| 218  | Server file was deleted while session was bound to it
| 219  | Client file has been blacklisted (IDENT)
| 220  | User has been blacklisted (BIND)
| 221  | Serialized transaction before upload completion
| 222  | Client file has expired
| 223  | User mismatch for client file identifier (IDENT)
| 224  | Too many sessions in connection (BIND)
| 225  | Invalid schema change (UPLOAD)
| 226  | Client query is invalid/malformed (IDENT, QUERY)
| 227  | Client tried to create an object that already exists outside their view (UPLOAD)
| 228  | Server permissions for this file ident have changed since the last time it was used (IDENT)
| 229  | Client tried to open a session before initial sync is complete (BIND)
| 230  | Client attempted a write that is disallowed by permissions, or modifies an \
object outside the current query - requires client reset (UPLOAD)
| 231  | Client attempted a write that is disallowed by permissions, or modifies an \
object outside the current query, and the server undid the modification (UPLOAD)
| 232  | Server migrated from PBS to FLX - migrate client to FLX (BIND)
| 233  | Bad progress information (ERROR)
| 234  | Server rolled back to PBS after FLX migration - revert FLX client migration (BIND)
