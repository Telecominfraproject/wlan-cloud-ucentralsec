# Mango Cloud MDU — OWSEC Requirements Specification

**Version:** 0.1  |  **Status:** For engineering review  
**Target repository:** `routerarchitects/ra-wlan-cloud-ucentralsec`  
**Design baseline:** Mango Cloud MDU – Subscriber Lifecycle and Network Activation Design Specification v0.2 (27 November 2026)

## 1. Purpose and scope

Reuse OWSEC as the sole identity and authentication authority for Residential and MDU subscribers. Support verified signup completion and reliable identity lifecycle notifications without owning occupancy, billing or network entitlement.

This document specifies required behavior, not verified existing functionality. New API paths, schemas and event names are proposed unless identified as existing in the baseline. Implementation details remain subject to contract finalization.

## 2. Functional requirements

### Identity and signup

- **MDU-SEC-01:** Reuse existing subscriber identity creation through authorized OWPROV signup. Return a stable user UUID and preserve it across profile changes.
- **MDU-SEC-02:** Reuse email-based verification and password setup. Provide trusted confirmation that both conditions are complete; neither account creation nor email verification alone proves signup completion.
- **MDU-SEC-03:** Support trusted identity/status lookup and reconciliation for lost signup responses without creating duplicate identities.

### Authentication and security

- **MDU-SEC-04:** Preserve existing subscriber OAuth2 contract, email/password, MFA, refresh, recovery and logout. Do not introduce MDU-specific tokens or depend on MDU, OWPROV or Billing availability for authentication.
- **MDU-SEC-05:** Validate token validity, revocation, account state and identity class; expose trusted subscriber UUID to authorized callers. Do not issue unrestricted sessions for unverified/incomplete or suspended identities.
- **MDU-SEC-06:** When MFA is required, challenge initialization failure shall fail closed; investigate and fix the existing fail-open finding identified in the login design.
- **MDU-SEC-07:** Apply existing token lifetimes, rate limits and non-enumerating errors. Protect credentials, verification codes, tokens and personal data from logs; redact legacy logout token paths.

### Lifecycle notifications

- **MDU-SEC-08:** Publish proposed user lifecycle events for administrative users and subscribers. USER_SIGNUP_COMPLETED shall represent initial verified email and configured password; distinguish it from USER_CREATED and USER_EMAIL_VERIFIED.
- **MDU-SEC-09:** Provide stable identity correlation and reliable delivery suitable for duplicate/stale-event handling and reconciliation by MDU. Events must not expose passwords, verification secrets or tokens.

## 3. Interfaces and communication

| Interface | Requirement |
| --- | --- |
| OWPROV → OWSEC | Existing authorized identity creation and verification mechanism; trusted lookup for reconciliation. |
| OWSUB → OWSEC | Existing `/api/v1/suboauth2` authentication proxy target and existing refresh, validation, recovery and logout behavior. |
| OWSEC → Kafka → MDU | Proposed identity lifecycle notifications; exact topic and envelope to be finalized. |

Proposed events: `USER_CREATED`, `USER_SIGNUP_COMPLETED`, `USER_UPDATED`, `USER_EMAIL_VERIFIED`, `USER_PASSWORD_CHANGED`, `USER_SUSPENDED`, `USER_REACTIVATED`, `USER_DELETED`.

## 4. Data ownership and persistence

OWSEC retains authoritative identity, password verification, MFA and session state. No MDU occupancy, PPSK or billing data.

## 5. Dependencies and implementation boundaries

OWPROV owns subscriber records/type; OWSUB proxies authentication; MDU confirms OWPROV signup and occupancy after the trusted completion signal. Existing Residential clients must remain compatible.

## 6. Acceptance criteria

| ID | Scenario and expected result |
| --- | --- |
| AC-SEC-01 | Existing Residential login, refresh, logout and recovery remain compatible (L01). |
| AC-SEC-02 | Unverified/incomplete/suspended identity cannot obtain unrestricted access (L03). |
| AC-SEC-03 | MFA challenge initialization failure denies authentication (L04). |
| AC-SEC-04 | Trusted subscriber UUID is available to authorized validation callers; invalid tokens are denied (L08–L09). |
| AC-SEC-05 | Verified email alone does not signal signup completion; configured password and verified email do (R06–R07). |
| AC-SEC-06 | Duplicate/delayed events do not require a new identity; secrets are absent from events and logs. |
| AC-SEC-07 | MDU or Billing outage does not prevent valid authentication (L06). |

## 7. Contract finalization / open items

Verify current subscriber OAuth2 implementation, MFA finding and email/password completion semantics. Finalize lifecycle event topic, delivery contract and trusted reconciliation interface. No source-code verification is implied.
