# OIDC login (SURFconext)

OWSEC can let users log in with an OpenID Connect provider such as SURFconext. A successful
OIDC login ends in a **normal OWSEC token**. owgw, owprov, owfms and the other services keep
validating tokens through OWSEC and need no changes. Refresh (`grant_type=refresh_token`) and
logout (`DELETE /api/v1/oauth2/{token}`) work as usual.

There are two entry points:

| Flow | For | How |
|---|---|---|
| Redirect flow | Browser UIs (patched `wlan-cloud-ucentralgw-ui`) | OWSEC is the OIDC client (authorization code + PKCE) |
| Token exchange | Backends that already did the OIDC login, e.g. a Next.js/NextAuth server | RFC 8693 grant on `/api/v1/oauth2` |

## Redirect flow

```
UI ── GET /api/v1/oidc/login?returnTo=<ui> ──> OWSEC ── 302 ──> SURFconext (login)
SURFconext ── 302 /api/v1/oidc/callback?code&state ──> OWSEC
     OWSEC: code -> tokens (client secret + PKCE), validates id_token, calls userinfo,
            finds/creates the user
OWSEC ── 302 <ui>?oidc_code=<one-time code> ──> UI
UI ── POST /api/v1/oauth2?grant_type=oidc_code {"code": "..."} ──> WebToken
```

* The `oidc_code` is single use and valid for 60 seconds, so the bearer token never appears in a URL.
* Errors come back as `<ui>?oidc_error=<reason>`. The reason is either a short string
  (`invalid_state`, `idp_access_denied`, `token_exchange_failed`, `invalid_id_token`, ...) or an
  OWSEC error number (`1503` no e-mail, `1504` no role, `1505` organization not allowed,
  `1509` identity conflict, `15` suspended).
* `returnTo` must have the same scheme, host and port as `openwifi.system.uri.ui` or one of the
  entries in `oidc.ui.allowed`.
* Pending logins and one-time codes are kept **in memory**. With more than one OWSEC replica, use sticky
  sessions for `/api/v1/oidc/*` and `/api/v1/oauth2?grant_type=oidc_code`.

## Token exchange (NextAuth)

```http
POST /api/v1/oauth2?grant_type=urn:ietf:params:oauth:grant-type:token-exchange
Content-Type: application/json

{
  "subject_token": "<SURFconext id_token>",
  "subject_token_type": "urn:ietf:params:oauth:token-type:id_token",
  "access_token": "<SURFconext access_token, optional: used to fetch userinfo claims>",
  "client_secret": "<oidc.exchange.secret>"
}
```

OWSEC checks:
- the id_token's RS256 signature against the provider's JWKS;
- `iss`, `exp` and `nbf`;
- that `aud` is one of `oidc.exchange.audiences` (and `azp` when there are several audiences);
- `client_secret`.

The nonce is not checked here; NextAuth checks it. If `access_token` is given, OWSEC fetches the
userinfo endpoint, and its `sub` must match the id_token's `sub`. The exchange is disabled while
`oidc.exchange.secret` or `oidc.exchange.audiences` is empty.

Minimal Auth.js (NextAuth v5) setup:

```ts
// auth.ts
import NextAuth from "next-auth";

const OWSEC = process.env.OWSEC_URL!; // e.g. https://sec.example.com:16001

export const { handlers, auth, signIn, signOut } = NextAuth({
  providers: [
    {
      id: "surfconext",
      name: "SURFconext",
      type: "oidc",
      issuer: process.env.SURFCONEXT_ISSUER, // e.g. https://connect.test2.surfconext.nl
      clientId: process.env.SURFCONEXT_CLIENT_ID,
      clientSecret: process.env.SURFCONEXT_CLIENT_SECRET,
      authorization: { params: { scope: "openid" } },
      checks: ["pkce", "state", "nonce"],
    },
  ],
  callbacks: {
    async jwt({ token, account }) {
      if (account?.id_token) {
        // First sign-in: exchange the SURFconext id_token for an OWSEC token.
        const res = await fetch(
          `${OWSEC}/api/v1/oauth2?grant_type=urn:ietf:params:oauth:grant-type:token-exchange`,
          {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({
              subject_token: account.id_token,
              subject_token_type: "urn:ietf:params:oauth:token-type:id_token",
              access_token: account.access_token,
              client_secret: process.env.OWSEC_EXCHANGE_SECRET,
            }),
          },
        );
        if (!res.ok) throw new Error(`OWSEC token exchange failed: ${res.status}`);
        const owsec = await res.json();
        token.owsecAccessToken = owsec.access_token;
        token.owsecRefreshToken = owsec.refresh_token;
        token.owsecExpiresAt = owsec.created + owsec.expires_in;
      }
      // Refresh later via POST /api/v1/oauth2?grant_type=refresh_token
      // with {"userId": <email>, "refreshToken": token.owsecRefreshToken}.
      return token;
    },
    async session({ session, token }) {
      // Only expose what the browser needs; prefer calling OpenWiFi from the server side.
      (session as any).owsecAccessToken = token.owsecAccessToken;
      return session;
    },
  },
  events: {
    async signOut(message) {
      const t = "token" in message ? message.token?.owsecAccessToken : undefined;
      if (t) await fetch(`${OWSEC}/api/v1/oauth2/${t}`, {
        method: "DELETE", headers: { Authorization: `Bearer ${t}` },
      });
    },
  },
});
```

Set `oidc.exchange.audiences` to the NextAuth app's SURFconext client id. That is usually a different
RP than the one OWSEC uses for the redirect flow.

## Users and roles

1. A user is matched on the OIDC subject: `oauthType = "oidc"` and `oauthUserInfo = <sub>`.
   SURFconext's `sub` is a stable pseudonymous identifier; do not key on e-mail.
2. If there's no match and `oidc.link.by.email = true`, an existing OWSEC user with the same e-mail
   is linked to the subject. That user keeps their password, if they have one. If the account is
   already linked to a *different* subject, the login is refused (`1509`).
3. Otherwise a new user is created without a password, so they can only log in through OIDC. The
   new user gets:
   - e-mail, plus a name from `name` or `given_name`/`family_name`;
   - `validated = true`;
   - `owner = oidc.user.owner`;
   - the role from the mapping below.
   Creation requires an `email` claim.
4. **Role mapping.** `oidc.role.map.<role>` lists `eduperson_entitlement` values, comma separated.
   - When several roles match, the highest wins: admin > noc > csr > installer > accounting > partner > subscriber.
   - `root` can never be granted through OIDC.
   - If no entitlement matches, `oidc.role.default` is used. If that is empty, a new user is refused (`1504`).
5. With `oidc.role.sync = true`, an existing OIDC user's role is updated on every login, but only when one of their
   entitlements explicitly maps to a role. Root users are never changed.
6. `oidc.allowed.organizations` restricts logins to the listed `schac_home_organization` values.
7. Suspended or blacklisted users are refused. OWSEC's own MFA is skipped for OIDC logins; MFA is
   the IdP's job (SURFconext can enforce it per institution).

## Configuration

| Key | Env (Docker, `TEMPLATE_CONFIG=true`) | Default | Notes |
|---|---|---|---|
| `oidc.enabled` | `OIDC_ENABLED` | `false` | |
| `oidc.issuer` | `OIDC_ISSUER` | `https://connect.test2.surfconext.nl` | Discovery is fetched from `<issuer>/.well-known/openid-configuration`. Production: `https://connect.surfconext.nl`. Check the exact value in the SP Dashboard. |
| `oidc.discovery.uri` | `OIDC_DISCOVERY_URI` | `<issuer>/.well-known/openid-configuration` | Override where discovery is fetched from; the `issuer` inside must still equal `oidc.issuer` |
| `oidc.client.id` / `oidc.client.secret` | `OIDC_CLIENT_ID` / `OIDC_CLIENT_SECRET` | | OWSEC's RP (redirect flow) |
| `oidc.redirect.uri` | `OIDC_REDIRECT_URI` | `<openwifi.system.uri.public>/api/v1/oidc/callback` | Must be registered at the IdP exactly as written |
| `oidc.scopes` | `OIDC_SCOPES` | `openid` | SURFconext releases attributes per its attribute release policy, not per scope |
| `oidc.ui.allowed` | `OIDC_UI_ALLOWED` | | Extra allowed `returnTo` origins |
| `oidc.exchange.audiences` | `OIDC_EXCHANGE_AUDIENCES` | | Client ids whose id_tokens may be exchanged |
| `oidc.exchange.secret` | `OIDC_EXCHANGE_SECRET` | | Shared secret for the exchange grant |
| `oidc.link.by.email` | `OIDC_LINK_BY_EMAIL` | `true` | |
| `oidc.role.default` | `OIDC_ROLE_DEFAULT` | | e.g. `csr`; `root` is not accepted |
| `oidc.role.sync` | `OIDC_ROLE_SYNC` | `true` | |
| `oidc.role.map.<role>` | `OIDC_ROLE_MAP_ADMIN`, `_NOC`, `_CSR`, `_INSTALLER`, `_ACCOUNTING` | | `partner`/`subscriber` can be set in the properties file |
| `oidc.allowed.organizations` | `OIDC_ALLOWED_ORGANIZATIONS` | | e.g. `surf.nl,uva.nl` |
| `oidc.user.owner` | `OIDC_USER_OWNER` | | Owner (entity) assigned to new users |
| `oidc.allow.insecure` | `OIDC_ALLOW_INSECURE` | `false` | Allows `http://` IdP and UI URLs. **Local testing only.** |

Outbound calls to the IdP use TLS with strict certificate checks against the system CA store.

## SURFconext SP Dashboard checklist

1. Create an **OIDC RP** in the test environment for OWSEC:
   - redirect URL: `https://<owsec-public>/api/v1/oidc/callback`;
   - grant: authorization code;
   - client type: confidential.
   PKCE is always sent.
2. Request attributes: `email`, `name`/`given_name`/`family_name`, `eduperson_entitlement` (for
   roles) and `schac_home_organization` if you restrict organizations.
3. For NextAuth, create a second RP with the Next.js callback URL
   (`https://<next>/api/auth/callback/surfconext`) and put its client id in `oidc.exchange.audiences`.
4. Once tested, move both RPs to production and switch `oidc.issuer`.
