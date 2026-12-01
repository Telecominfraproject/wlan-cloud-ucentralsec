#!/usr/bin/env bash
#
# End-to-end test of OWSEC OIDC login against the local Keycloak from
# wlan-cloud-ucentral-deploy/docker-compose/docker-compose.owsec-dev.yml.
#
#   docker compose -f docker-compose.yml -f docker-compose.owsec-dev.yml up -d --build owsec keycloak
#   ./oidc_e2e.sh
#
set -uo pipefail

OWSEC=${OWSEC:-https://localhost:16001}
KC=${KC:-http://localhost:8080/realms/openwifi}
RETURN_TO=${RETURN_TO:-http://localhost:3000/}
EXCHANGE_SECRET=${EXCHANGE_SECRET:-exchange-dev-secret}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

pass=0; fail=0
ok()   { echo "PASS: $*"; pass=$((pass+1)); }
bad()  { echo "FAIL: $*"; fail=$((fail+1)); }
check() { local desc=$1 expected=$2 actual=$3; [[ "$actual" == "$expected" ]] && ok "$desc" || bad "$desc (expected '$expected', got '$actual')"; }
json() { python3 -c "import json,sys; d=json.load(sys.stdin); print(eval(sys.argv[1]))" "$1"; }
location() { grep -i '^location:' "$1" | tail -1 | sed 's/^[Ll]ocation: *//' | tr -d '\r'; }
status() { head -1 "$1" | awk '{print $2}'; }
qparam() { python3 -c "import sys,urllib.parse as u; print(u.parse_qs(u.urlparse(sys.argv[1]).query).get(sys.argv[2],[''])[0])" "$1" "$2"; }

echo "== Redirect flow (alice, entitlement admin via userinfo)"
curl -sk -o /dev/null -D "$TMP/h1" "$OWSEC/api/v1/oidc/login?returnTo=$(python3 -c 'import sys,urllib.parse as u;print(u.quote(sys.argv[1],safe=""))' "$RETURN_TO")"
check "login redirects (302)" 302 "$(status "$TMP/h1")"
AUTH_URL=$(location "$TMP/h1")
[[ "$AUTH_URL" == "$KC"/protocol/openid-connect/auth* ]] && ok "redirect goes to IdP authorize endpoint" || bad "authorize URL: $AUTH_URL"
[[ "$(qparam "$AUTH_URL" code_challenge_method)" == "S256" ]] && ok "PKCE S256 sent" || bad "no PKCE"

curl -s -c "$TMP/jar" -b "$TMP/jar" "$AUTH_URL" > "$TMP/login.html"
ACTION=$(python3 -c "import re,html,sys; m=re.search(r'id=\"kc-form-login\"[^>]*action=\"([^\"]+)\"', open(sys.argv[1]).read()) or re.search(r'action=\"([^\"]+)\"', open(sys.argv[1]).read()); print(html.unescape(m.group(1)))" "$TMP/login.html")
curl -s -c "$TMP/jar" -b "$TMP/jar" -o /dev/null -D "$TMP/h2" --data-urlencode username=alice --data-urlencode password=alice "$ACTION"
CALLBACK=$(location "$TMP/h2")
[[ "$CALLBACK" == "$OWSEC"/api/v1/oidc/callback* ]] && ok "IdP redirects to OWSEC callback" || bad "callback: $CALLBACK"

curl -sk -o /dev/null -D "$TMP/h3" "$CALLBACK"
BACK=$(location "$TMP/h3")
CODE=$(qparam "$BACK" oidc_code)
[[ -n "$CODE" ]] && ok "callback returns to UI with oidc_code" || bad "callback returned: $BACK"

curl -sk -o "$TMP/tok.json" -w '%{http_code}' -H 'Content-Type: application/json' \
  -d "{\"code\":\"$CODE\"}" "$OWSEC/api/v1/oauth2?grant_type=oidc_code" > "$TMP/code"
check "oidc_code redeems for a token (200)" 200 "$(cat "$TMP/code")"
TOKEN=$(json 'd["access_token"]' < "$TMP/tok.json")

curl -sk -H "Authorization: Bearer $TOKEN" "$OWSEC/api/v1/oauth2?me=true" > "$TMP/me.json"
check "token works (/oauth2?me=true email)" "alice@example.org" "$(json 'd["email"]' < "$TMP/me.json")"
check "role mapped from entitlement" "admin" "$(json 'd["userRole"]' < "$TMP/me.json")"

check "oidc_code is single use (403)" 403 "$(curl -sk -o /dev/null -w '%{http_code}' -H 'Content-Type: application/json' -d "{\"code\":\"$CODE\"}" "$OWSEC/api/v1/oauth2?grant_type=oidc_code")"

check "password login refused for OIDC-only user (403)" 403 "$(curl -sk -o /dev/null -w '%{http_code}' -H 'Content-Type: application/json' -d '{"userId":"alice@example.org","password":""}' "$OWSEC/api/v1/oauth2")"

check "logout (DELETE /oauth2/{token})" 204 "$(curl -sk -o /dev/null -w '%{http_code}' -X DELETE -H "Authorization: Bearer $TOKEN" "$OWSEC/api/v1/oauth2/$TOKEN")"

echo "== Redirect flow negative cases"
check "returnTo outside whitelist (400)" 400 "$(curl -sk -o /dev/null -w '%{http_code}' "$OWSEC/api/v1/oidc/login?returnTo=https%3A%2F%2Fevil.example.com%2F")"
curl -sk -o /dev/null -D "$TMP/h4" "$OWSEC/api/v1/oidc/callback?code=x&state=forged"
[[ "$(location "$TMP/h4")" == *oidc_error=invalid_state* ]] && ok "forged state -> oidc_error=invalid_state" || bad "forged state: $(location "$TMP/h4")"

echo "== Token exchange (bob via client nextauth, entitlement noc in id_token)"
curl -s -d grant_type=password -d client_id=nextauth -d client_secret=nextauth-dev-secret \
  -d username=bob -d password=bob -d scope=openid "$KC/protocol/openid-connect/token" > "$TMP/kc.json"
ID_TOKEN=$(json 'd["id_token"]' < "$TMP/kc.json")
AT=$(json 'd["access_token"]' < "$TMP/kc.json")
X="$OWSEC/api/v1/oauth2?grant_type=urn:ietf:params:oauth:grant-type:token-exchange"

body() { printf '{"subject_token":"%s","subject_token_type":"urn:ietf:params:oauth:token-type:id_token","access_token":"%s","client_secret":"%s"}' "$1" "$2" "$3"; }

curl -sk -o "$TMP/x.json" -w '%{http_code}' -H 'Content-Type: application/json' -d "$(body "$ID_TOKEN" "$AT" "$EXCHANGE_SECRET")" "$X" > "$TMP/code"
check "exchange returns token (200)" 200 "$(cat "$TMP/code")"
XT=$(json 'd.get("access_token","")' < "$TMP/x.json")
curl -sk -H "Authorization: Bearer $XT" "$OWSEC/api/v1/oauth2?me=true" > "$TMP/me2.json"
check "exchanged token works" "bob@example.org" "$(json 'd["email"]' < "$TMP/me2.json")"
check "exchanged user role" "noc" "$(json 'd["userRole"]' < "$TMP/me2.json")"

check "wrong exchange secret (403)" 403 "$(curl -sk -o /dev/null -w '%{http_code}' -H 'Content-Type: application/json' -d "$(body "$ID_TOKEN" "" wrong)" "$X")"
TAMPERED=$(python3 -c "
import sys,base64,json
h,p,s=sys.argv[1].split('.')
d=json.loads(base64.urlsafe_b64decode(p+'='*(-len(p)%4)))
d['email']='mallory@example.org'
p=base64.urlsafe_b64encode(json.dumps(d).encode()).decode().rstrip('=')
print('.'.join([h,p,s]))" "$ID_TOKEN")
check "tampered id_token (403)" 403 "$(curl -sk -o /dev/null -w '%{http_code}' -H 'Content-Type: application/json' -d "$(body "$TAMPERED" "" "$EXCHANGE_SECRET")" "$X")"
NONE_ALG=$(python3 -c "
import sys,base64,json
h,p,s=sys.argv[1].split('.')
h=base64.urlsafe_b64encode(json.dumps({'alg':'HS256','typ':'JWT'}).encode()).decode().rstrip('=')
print('.'.join([h,p,s]))" "$ID_TOKEN")
check "alg switched to HS256 (403)" 403 "$(curl -sk -o /dev/null -w '%{http_code}' -H 'Content-Type: application/json' -d "$(body "$NONE_ALG" "" "$EXCHANGE_SECRET")" "$X")"

echo
echo "passed: $pass, failed: $fail"
[[ $fail -eq 0 ]]
