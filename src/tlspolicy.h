/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include "types.h"

#include <QByteArray>
#include <QNetworkRequest>
#include <QString>
#include <QStringList>

namespace KateAi
{

// How aggressively TLS key exchange prefers post-quantum (hybrid) groups.
//
// Every provider endpoint Kate talks to is TLS 1.3 capable and current OpenSSL
// builds already prefer the X25519/ML-KEM hybrids, but that order is a process
// setting the provider cannot influence and a user may want to force (or avoid)
// it. Pinning the group list per request makes the choice explicit, predictable
// and auditable per provider instead of depending on an ambient OpenSSL default.
enum class PostQuantumMode {
    // Prefer hybrid PQ key exchange, fall back to classical X25519/ECDHE.
    Prefer,
    // Require a hybrid PQ group. TLS 1.3 only; a server that cannot negotiate
    // one fails the handshake instead of silently using classical ECDHE.
    Require,
    // Do not pin anything; leave the OpenSSL/library default alone.
    Off,
};

QString postQuantumModeId(PostQuantumMode mode);
QString postQuantumModeLabel(PostQuantumMode mode);
PostQuantumMode postQuantumModeFromId(const QString &id);

// The TLS group list sent to the backend for a mode. `Require`/`Prefer` name
// the ML-KEM hybrids first, then the classical fallback (only for `Prefer`).
// An empty list means "do not pin a group list".
QStringList postQuantumGroupPreference(PostQuantumMode mode);

// The OpenSSL TLS 1.3 group spec ("X25519MLKEM768:SecP256r1MLKEM768:x25519").
// Empty when the mode is Off or the local OpenSSL build cannot offer a PQ
// group, so an old library degrades to the default instead of failing every
// request.
QByteArray postQuantumGroupSpec(PostQuantumMode mode);

// True when the active TLS backend can actually negotiate a PQ hybrid group.
// Uses QSslSocket::availableBackends()/activeBackend() plus the OpenSSL build
// version, and is cached because it never changes during a process.
bool postQuantumAvailable();

// Applies the policy to an outgoing request: certificate verification, a TLS
// 1.3 floor for Require, and the backend `Groups` option when supported.
void applyTlsPolicy(QNetworkRequest &request, PostQuantumMode mode);

// The mode to use for a provider given the user setting. Today every provider
// gets the user's choice; this indirection is where a per-provider exception
// would live (for example a gateway known to break on hybrid groups).
PostQuantumMode tlsPolicyForProvider(const Settings &settings, Provider provider);

// Convenience: resolves the mode for `provider` and applies it.
void applyTlsPolicy(QNetworkRequest &request, const Settings &settings, Provider provider);

// Convenience for post-quantum-hardening requests that are not tied to a model
// provider (web search, MCP, OTLP, ACP downloads, voice): the mode is the user
// setting regardless of which host is contacted.
void applyTlsPolicy(QNetworkRequest &request, const Settings &settings);

} // namespace KateAi
