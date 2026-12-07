#pragma once

#include <QString>

#include <functional>

class QObject;

// An idle P1P's Wi-Fi sleeps, and macOS then fails connections to it with Host unreachable
// until traffic wakes it. Every Bambu LAN connection that fails before it opens calls
// wakeBambu and retries BambuWakeDelay later, for up to BambuWakeAttempts attempts in all.
constexpr int BambuWakeAttempts = 4;
constexpr int BambuWakeDelay = 2000;

// Sends the printer at host the SSDP search findBambuSerial sends, without waiting for a reply.
void wakeBambu(const QString &host);

// Asks the Bambu Lab printer at host for its serial number with an SSDP M-SEARCH sent straight
// to it on UDP 2021 and 1990, the ports Bambu printers answer discovery on. The reply's USN
// header is the serial. The search repeats BambuWakeAttempts times BambuWakeDelay apart while a
// sleeping printer wakes. done gets an empty string when host does not resolve or no printer
// answers within three seconds of the last search. Callbacks run on context's thread and stop
// if it is destroyed.
void findBambuSerial(const QString &host, QObject *context, std::function<void(const QString &serial)> done);
