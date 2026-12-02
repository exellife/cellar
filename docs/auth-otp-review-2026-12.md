# Auth review: OTP, first sign-in, email delivery, passkeys (2026-12)

Status: **observations only, nothing changed in code.** Fixes and the email-provider
decision are pending discussion.

## 1. How first sign-in works today

1. `POST /auth/register` `{email, password, role?}` (`src/engine/api.c` `cel_api_register`)
   - Validates email syntax, password length 8..128, role against the self-signup whitelist.
   - `cel_auth_register` (`src/core/auth.c`) writes user + password identity atomically.
   - On a genuinely new account, `send_email_verification()` emails a 6-digit code
     (only if SMTP is configured).
   - Default response is a uniform **202** for both "new" and "email already exists"
     (no enumeration oracle, no auto-login). `CEL_REGISTER_AUTOLOGIN=1` restores
     201 + token / 409.
2. Client logs in via `POST /auth/login`.
3. Client submits the code via `POST /auth/verify-email` `{code}` (Bearer required).
4. `POST /auth/verify-email/resend` (Bearer) re-sends a code.

Unverified users **can** log in. The engine does not gate on `email_verified`; apps
enforce it in hooks (e.g. `apps/classifieds/hooks.lua` gates posting/contact).

## 2. OTP implementation: what is good

- Code generation: `cel_random_code` → libsodium `randombytes_uniform` (CSPRNG, unbiased),
  leading zeros preserved.
- Only `sha256(code)` is stored (`cel_email_verifications`).
- TTL 15 min, single use (row deleted on success), max 5 wrong attempts per code.
- One pending code per user; new code resets attempts.
- 60 s server-side resend cooldown + per-cycle send cap.
- Per-IP rate limit on every `/auth/*` route; per-recipient mail throttle
  (canonicalized address: lowercase, `+tag` stripped, gmail dots removed), with a
  separate bucket for notification mail so it can't starve auth mail.
- Header-injection guard (CR/LF) on to/subject/from; SMTP credentials redacted in logs.

## 3. Findings (not fixed yet)

### F1. Pre-account-takeover via OAuth auto-link (medium/high, only with trusted domains)
`cel_auth_oauth_login` links a federated identity to an existing account with the same
email when `CEL_OAUTH_<NAME>_TRUSTED_DOMAINS` trusts the domain, and then marks the
email verified. It does not check whether that existing account was itself verified.

Scenario: attacker registers `victim@gmail.com` with a password they know (never
verifies). Victim later signs in with Google → linked to the attacker-created account →
attacker's password identity still works → attacker has access to the victim's account.

Fix options: when linking to an account with `email_verified_at IS NULL`, delete its
`password` identity and its sessions/device tokens (or refuse the link and ask the user to
reset the password).

### F2. Permanent verification lockout (low, UX)
`EMAIL_MAX_SENDS = 10` counts sends per pending cycle and is only reset when the code is
consumed. A real user who burns 10 resends can never receive another code.
Fix: time-window the cap (e.g. reset `sends` after 24 h since first send).

### F3. Orphan session on register (low, hygiene)
`cel_auth_register` always inserts a session row; in the default (no-autologin) mode the
raw token is discarded. Not exploitable, just table clutter. Fix: only issue the session
when autologin is on.

### F4. Password reset doesn't mark email verified (low, UX)
Redeeming a reset link proves inbox control; it could set `email_verified_at`.

### F5. Unkeyed code hash (low, optional)
`sha256` of a 6-digit code is reversible instantly by anyone who can read the DB. Short
TTL limits the impact. Optional hardening: HMAC-SHA256 with a server-side key.

## 4. Email delivery: the open question

The mailer (`src/core/mailer.{c,h}`) is plain SMTP via libcurl, configured by env:

```
CEL_SMTP_URL=smtps://smtp.provider.com:465   # or smtp://host:587 + STARTTLS
CEL_SMTP_USER=...
CEL_SMTP_PASS=...
CEL_SMTP_TLS=require
CEL_MAIL_FROM=noreply@yourdomain
CEL_MAIL_FROM_NAME=...
```

So any SMTP-capable provider works with **zero code changes**. Test with
`cellar send-test-mail you@example.com`.

Options (prices/free tiers from memory, **verify current terms before choosing**):

| Option | Cost | Notes |
|---|---|---|
| Amazon SES | ~$0.10 / 1,000 emails | Cheapest at scale. Starts in sandbox; needs production-access request. |
| Resend | free ~3,000/mo (100/day) | Simple setup, good DX, SMTP supported. |
| Brevo | free ~300/day | SMTP relay included in free plan. |
| Mailjet | free ~6,000/mo (200/day) | SMTP relay. |
| SMTP2GO | free ~1,000/mo | SMTP-first. |
| Postmark | paid (small free dev tier) | Best deliverability reputation for transactional mail. |
| Self-hosted Postfix on a VPS | VPS cost only | Runbook: `docs/email-mta-setup.md`. Needs port 25 + PTR; you own IP reputation; Outlook is hard for small senders. |

Whichever is chosen, the sending domain needs SPF, DKIM (provider key) and DMARC
(start `p=none`). Never send directly from the home box (residential IP, port 25 blocked).

## 5. Passkeys (WebAuthn): recommended next step

Not implemented yet. Passkeys are the strongest and cheapest login: phishing-resistant,
no shared secret on the server (only a public key), nothing sent per login.

Proposed shape:
- New identity provider `'webauthn'` in `cel_identities`
  (`provider_uid` = credential id, `secret` = COSE public key + sign counter), or a
  dedicated `cel_webauthn_credentials` table.
- Endpoints: `POST /auth/passkey/register/options|verify` (Bearer) and
  `POST /auth/passkey/login/options|verify` (public, rate-limited).
- Challenges stored server-side with short TTL, single use (same pattern as MFA challenges).
- Verification in C: ES256 (P-256) and EdDSA via libsodium/OpenSSL; parse CBOR
  attestation/assertion (a small CBOR parser or a vendored lib such as libfido2's parts).
- RP ID per app (`_mail`-style per-bundle config), origin check against `CEL_APP_URL`.
- Flow: register with email → verify email code → prompt to add a passkey → daily login
  with passkey; email code + TOTP/recovery codes remain as recovery.
- Passkey login satisfies MFA by itself (user verification), so skip the TOTP challenge.

## 7. Decision: Sign in with Google + Apple (no email sender for now)

Decided 2026-12-02: account creation via Google and Apple only; passkeys next; password
signup off. No SMTP provider needed for this phase.

Cost: Google is free. Apple needs the Apple Developer Program ($99/yr). App Store
guideline 4.8 requires Sign in with Apple in an iOS app that offers Google sign-in.

### Config (what exists today)

Env:
```
CEL_OAUTH_PROVIDERS=google,apple
CEL_OAUTH_GOOGLE_CLIENT_ID=xxxx.apps.googleusercontent.com   # web client id
CEL_OAUTH_APPLE_CLIENT_ID=com.yourapp.id                      # bundle id or Services ID
CEL_OAUTH_GOOGLE_TRUSTED_DOMAINS=gmail.com,googlemail.com
CEL_OAUTH_APPLE_TRUSTED_DOMAINS=privaterelay.appleid.com,icloud.com,me.com,mac.com
```
Issuer + JWKS for `google` and `apple` are built in (`src/core/oauth.c`
`provider_defaults`). Per-app client id can be set in the bundle `_oauth.<provider>.client_id`.
Apple's string `"email_verified": "true"` is handled.

Bundle: a role with `"self_register": true` in `_roles` is required for OAuth
auto-provisioning (`cel_role_default_signup`).

Client: obtain the provider ID token, `POST /auth/oauth {provider, id_token, nonce?}`.
Apple sends the user's name only on the first authorization; the client must capture it.

### Gaps found (need code changes; not fixed yet)

**G1. One audience per provider; strict `azp` check breaks Google on mobile.**
`cel_oauth_verify` accepts a single expected audience and rejects any token whose `azp`
differs from it. In practice:
- Google iOS/Android with `serverClientID`: `aud` = web client id, `azp` = iOS/Android
  client id → rejected ("azp mismatch").
- Apple: native iOS tokens have `aud` = bundle id, web tokens have `aud` = Services ID →
  only one of the two can be accepted.
Fix: allow a list of accepted client ids per provider (`CLIENT_ID=a,b,c` and/or bundle
list) and accept `azp` if it is in that list.

**G2. Password signup can't be disabled while keeping OAuth signup.**
Both `/auth/register` and OAuth auto-provisioning use the same `self_register` role.
Fix: a switch such as `CEL_PASSWORD_SIGNUP=0` (or a bundle flag) that makes
`/auth/register` return 403 while OAuth still provisions.

**G3. New OAuth users aren't marked email-verified unless the domain is trusted.**
`email_verified_at` is set only when the email's domain is in TRUSTED_DOMAINS. Google
Workspace users (custom domains) and Apple users sharing a real non-Apple address stay
"unverified", so app gates like classifieds' `email_not_verified` would block them.
Fix: on fresh provisioning (no existing account), trust the provider's
`email_verified=true` from google/apple; keep the allow-list only for linking to an
existing account (the H-3 concern).

Order: G2 + F1 together (removes the password path), then G1 (needed for any mobile
client), then G3.

## 8. Suggested order (updated)

1. Google + Apple sign-in: fix G2 (+F1), G1, G3; configure providers.
2. Fix F1 (before enabling any OAuth trusted domains), then F2.
3. Passkeys.
4. F3–F5 as cleanup.
