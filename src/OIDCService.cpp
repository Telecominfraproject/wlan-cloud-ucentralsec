//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//
//	OpenID Connect (e.g. SURFconext) login support. See OIDCService.h and OIDC.md.
//

#include "OIDCService.h"

#include <algorithm>
#include <memory>
#include <sstream>

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>

#include "Poco/Base64Decoder.h"
#include "Poco/Base64Encoder.h"
#include "Poco/Crypto/EVPPKey.h"
#include "Poco/JSON/Array.h"
#include "Poco/JSON/Parser.h"
#include "Poco/JWT/Signer.h"
#include "Poco/JWT/Token.h"
#include "Poco/Net/Context.h"
#include "Poco/Net/HTMLForm.h"
#include "Poco/Net/HTTPBasicCredentials.h"
#include "Poco/Net/HTTPClientSession.h"
#include "Poco/Net/HTTPRequest.h"
#include "Poco/Net/HTTPResponse.h"
#include "Poco/Net/HTTPSClientSession.h"
#include "Poco/StreamCopier.h"
#include "Poco/String.h"
#include "Poco/StringTokenizer.h"
#include "Poco/URI.h"

#include "AuthService.h"
#include "StorageService.h"
#include "framework/MicroServiceFuncs.h"
#include "framework/utils.h"

namespace OpenWifi {

	const std::string OIDCService::TOKEN_EXCHANGE_GRANT{
		"urn:ietf:params:oauth:grant-type:token-exchange"};
	const std::string OIDCService::ID_TOKEN_TYPE{"urn:ietf:params:oauth:token-type:id_token"};
	const std::string OIDCService::LOGIN_CODE_GRANT{"oidc_code"};
	const std::string OIDCService::OAUTH_TYPE{"oidc"};

	namespace {

		std::string Base64UrlEncode(const unsigned char *Data, std::size_t Len) {
			std::ostringstream os;
			Poco::Base64Encoder enc(os);
			enc.rdbuf()->setLineLength(0);
			enc.write(reinterpret_cast<const char *>(Data), (std::streamsize)Len);
			enc.close();
			std::string S = os.str();
			std::replace(S.begin(), S.end(), '+', '-');
			std::replace(S.begin(), S.end(), '/', '_');
			S.erase(std::remove(S.begin(), S.end(), '='), S.end());
			return S;
		}

		std::string Base64UrlDecode(std::string S) {
			std::replace(S.begin(), S.end(), '-', '+');
			std::replace(S.begin(), S.end(), '_', '/');
			while (S.size() % 4)
				S += '=';
			std::istringstream is(S);
			Poco::Base64Decoder dec(is);
			std::string Out;
			Poco::StreamCopier::copyToString(dec, Out);
			return Out;
		}

		std::string RandomToken(std::size_t Bytes = 32) {
			std::vector<unsigned char> Buf(Bytes);
			if (RAND_bytes(Buf.data(), (int)Buf.size()) != 1)
				throw Poco::RuntimeException("RAND_bytes failed");
			return Base64UrlEncode(Buf.data(), Buf.size());
		}

		std::string PkceChallenge(const std::string &Verifier) {
			unsigned char Digest[SHA256_DIGEST_LENGTH];
			SHA256(reinterpret_cast<const unsigned char *>(Verifier.data()), Verifier.size(),
				   Digest);
			return Base64UrlEncode(Digest, sizeof(Digest));
		}

		bool ConstantTimeEquals(const std::string &A, const std::string &B) {
			if (A.size() != B.size())
				return false;
			unsigned char R = 0;
			for (std::size_t i = 0; i < A.size(); ++i)
				R |= (unsigned char)(A[i] ^ B[i]);
			return R == 0;
		}

		std::set<std::string> SplitList(const std::string &S) {
			std::set<std::string> R;
			Poco::StringTokenizer T(S, ", ", Poco::StringTokenizer::TOK_TRIM |
												 Poco::StringTokenizer::TOK_IGNORE_EMPTY);
			for (const auto &i : T)
				R.insert(i);
			return R;
		}

		//	A claim may be released as a string or as an array of strings.
		std::set<std::string> ClaimValues(const Poco::JSON::Object::Ptr &Claims,
										  const std::string &Name) {
			std::set<std::string> R;
			if (Claims.isNull() || !Claims->has(Name))
				return R;
			auto V = Claims->get(Name);
			if (V.type() == typeid(Poco::JSON::Array::Ptr)) {
				auto A = V.extract<Poco::JSON::Array::Ptr>();
				for (std::size_t i = 0; i < A->size(); ++i)
					R.insert(A->get(i).toString());
			} else if (!V.isEmpty()) {
				R.insert(V.toString());
			}
			return R;
		}

		std::string ClaimString(const Poco::JSON::Object::Ptr &Claims, const std::string &Name) {
			auto V = ClaimValues(Claims, Name);
			return V.empty() ? std::string{} : *V.begin();
		}

		Poco::SharedPtr<Poco::Crypto::RSAKey> RSAKeyFromJWK(const std::string &N,
															const std::string &E) {
			auto NB = Base64UrlDecode(N);
			auto EB = Base64UrlDecode(E);
			if (NB.empty() || EB.empty())
				return {};

			BIGNUM *n = BN_bin2bn(reinterpret_cast<const unsigned char *>(NB.data()),
								  (int)NB.size(), nullptr);
			BIGNUM *e = BN_bin2bn(reinterpret_cast<const unsigned char *>(EB.data()),
								  (int)EB.size(), nullptr);
			RSA *rsa = RSA_new();
			if (n == nullptr || e == nullptr || rsa == nullptr ||
				RSA_set0_key(rsa, n, e, nullptr) != 1) {
				BN_free(n);
				BN_free(e);
				RSA_free(rsa);
				return {};
			}
			//	rsa now owns n and e
			EVP_PKEY *pkey = EVP_PKEY_new();
			if (pkey == nullptr || EVP_PKEY_assign_RSA(pkey, rsa) != 1) {
				RSA_free(rsa);
				EVP_PKEY_free(pkey);
				return {};
			}
			//	EVPPKey duplicates the key, so we free ours afterwards.
			Poco::SharedPtr<Poco::Crypto::RSAKey> Key;
			try {
				Poco::Crypto::EVPPKey EK(pkey);
				Key = new Poco::Crypto::RSAKey(EK);
			} catch (...) {
			}
			EVP_PKEY_free(pkey);
			return Key;
		}

		Poco::JSON::Object::Ptr ParseObject(const std::string &S) {
			Poco::JSON::Parser P;
			return P.parse(S).extract<Poco::JSON::Object::Ptr>();
		}

		std::string WithQuery(const std::string &Base, const std::string &Name,
							  const std::string &Value) {
			Poco::URI U(Base);
			U.addQueryParameter(Name, Value);
			return U.toString();
		}

	} // namespace

	int OIDCService::Start() {
		poco_information(Logger(), "Starting...");

		Enabled_ = MicroServiceConfigGetBool("oidc.enabled", false);
		if (!Enabled_) {
			poco_information(Logger(), "OIDC login is disabled.");
			return 0;
		}

		Issuer_ = MicroServiceConfigGetString("oidc.issuer", "");
		while (!Issuer_.empty() && Issuer_.back() == '/')
			Issuer_.pop_back();
		DiscoveryURI_ = MicroServiceConfigGetString("oidc.discovery.uri", "");
		if (DiscoveryURI_.empty())
			DiscoveryURI_ = Issuer_ + "/.well-known/openid-configuration";
		ClientId_ = MicroServiceConfigGetString("oidc.client.id", "");
		ClientSecret_ = MicroServiceConfigGetString("oidc.client.secret", "");
		RedirectURI_ = MicroServiceConfigGetString("oidc.redirect.uri", "");
		if (RedirectURI_.empty())
			RedirectURI_ = MicroServicePublicEndPoint() + "/api/v1/oidc/callback";
		Scopes_ = MicroServiceConfigGetString("oidc.scopes", "openid");
		AllowInsecure_ = MicroServiceConfigGetBool("oidc.allow.insecure", false);

		AllowedUIs_.clear();
		if (!MicroServiceGetUIURI().empty())
			AllowedUIs_.push_back(MicroServiceGetUIURI());
		for (const auto &u : SplitList(MicroServiceConfigGetString("oidc.ui.allowed", "")))
			AllowedUIs_.push_back(u);

		ExchangeAudiences_ = SplitList(MicroServiceConfigGetString("oidc.exchange.audiences", ""));
		ExchangeSecret_ = MicroServiceConfigGetString("oidc.exchange.secret", "");
		LinkByEmail_ = MicroServiceConfigGetBool("oidc.link.by.email", true);
		RoleSync_ = MicroServiceConfigGetBool("oidc.role.sync", true);
		DefaultRole_ = MicroServiceConfigGetString("oidc.role.default", "");
		AllowedOrganizations_ =
			SplitList(MicroServiceConfigGetString("oidc.allowed.organizations", ""));
		UserOwner_ = MicroServiceConfigGetString("oidc.user.owner", "");

		//	Highest privilege first. ROOT can never be granted through OIDC.
		RoleMap_.clear();
		for (const auto &Role :
			 {SecurityObjects::ADMIN, SecurityObjects::NOC, SecurityObjects::CSR,
			  SecurityObjects::INSTALLER, SecurityObjects::ACCOUNTING, SecurityObjects::PARTNER,
			  SecurityObjects::SUBSCRIBER}) {
			auto Name = SecurityObjects::UserTypeToString(Role);
			auto Entitlements =
				SplitList(MicroServiceConfigGetString("oidc.role.map." + Name, ""));
			if (!Entitlements.empty())
				RoleMap_.emplace_back(Role, Entitlements);
		}

		if (!DefaultRole_.empty()) {
			auto R = SecurityObjects::UserTypeFromString(DefaultRole_);
			if (R == SecurityObjects::UNKNOWN || R == SecurityObjects::ROOT) {
				poco_error(Logger(), fmt::format("oidc.role.default '{}' is not allowed, ignoring.",
												 DefaultRole_));
				DefaultRole_.clear();
			}
		}

		if (Issuer_.empty() || ClientId_.empty()) {
			poco_error(Logger(), "oidc.issuer and oidc.client.id must be set. OIDC disabled.");
			Enabled_ = false;
			return 0;
		}

		//	Discovery and keys are loaded lazily as well, so a temporarily unreachable IdP does
		//	not prevent OWSEC from starting.
		if (LoadDiscovery())
			LoadKeys(true);

		poco_information(Logger(), fmt::format("OIDC login enabled for issuer {}", Issuer_));
		return 0;
	}

	void OIDCService::Stop() {
		poco_information(Logger(), "Stopping...");
		poco_information(Logger(), "Stopped...");
	}

	//	--------------------------------------------------------------------------------------
	//	HTTP helpers
	//	--------------------------------------------------------------------------------------

	static std::unique_ptr<Poco::Net::HTTPClientSession> MakeSession(const Poco::URI &U,
																	 bool AllowInsecure) {
		std::unique_ptr<Poco::Net::HTTPClientSession> S;
		if (U.getScheme() == "https") {
			Poco::Net::Context::Ptr Ctx = new Poco::Net::Context(
				Poco::Net::Context::TLS_CLIENT_USE, "", Poco::Net::Context::VERIFY_STRICT, 9, true);
			S = std::make_unique<Poco::Net::HTTPSClientSession>(U.getHost(), U.getPort(), Ctx);
		} else if (U.getScheme() == "http" && AllowInsecure) {
			S = std::make_unique<Poco::Net::HTTPClientSession>(U.getHost(), U.getPort());
		} else {
			throw Poco::InvalidArgumentException("URL scheme not allowed: " + U.toString());
		}
		S->setTimeout(Poco::Timespan(10, 0));
		return S;
	}

	bool OIDCService::HttpGet(const std::string &URL, const std::string &BearerToken,
							  std::string &Response) {
		try {
			Poco::URI U(URL);
			auto S = MakeSession(U, AllowInsecure_);
			std::string Path = U.getPathAndQuery().empty() ? "/" : U.getPathAndQuery();
			Poco::Net::HTTPRequest Req(Poco::Net::HTTPRequest::HTTP_GET, Path,
									   Poco::Net::HTTPMessage::HTTP_1_1);
			Req.set("Accept", "application/json");
			if (!BearerToken.empty())
				Req.set("Authorization", "Bearer " + BearerToken);
			S->sendRequest(Req);
			Poco::Net::HTTPResponse Res;
			auto &is = S->receiveResponse(Res);
			Response.clear();
			Poco::StreamCopier::copyToString(is, Response);
			if (Res.getStatus() != Poco::Net::HTTPResponse::HTTP_OK) {
				poco_warning(Logger(), fmt::format("GET {} returned {}", U.getPath(),
												   (int)Res.getStatus()));
				return false;
			}
			return true;
		} catch (const Poco::Exception &E) {
			poco_warning(Logger(), fmt::format("GET {} failed: {}", URL, E.displayText()));
		}
		return false;
	}

	bool OIDCService::HttpPostForm(const std::string &URL,
								   const std::vector<std::pair<std::string, std::string>> &Fields,
								   std::string &Response) {
		try {
			Poco::URI U(URL);
			auto S = MakeSession(U, AllowInsecure_);
			std::string Path = U.getPathAndQuery().empty() ? "/" : U.getPathAndQuery();
			Poco::Net::HTTPRequest Req(Poco::Net::HTTPRequest::HTTP_POST, Path,
									   Poco::Net::HTTPMessage::HTTP_1_1);
			Req.set("Accept", "application/json");
			Poco::Net::HTTPBasicCredentials Creds(ClientId_, ClientSecret_);
			Creds.authenticate(Req);

			Poco::Net::HTMLForm Form;
			Form.setEncoding(Poco::Net::HTMLForm::ENCODING_URL);
			for (const auto &[k, v] : Fields)
				Form.add(k, v);
			Form.prepareSubmit(Req);
			auto &os = S->sendRequest(Req);
			Form.write(os);

			Poco::Net::HTTPResponse Res;
			auto &is = S->receiveResponse(Res);
			Response.clear();
			Poco::StreamCopier::copyToString(is, Response);
			if (Res.getStatus() != Poco::Net::HTTPResponse::HTTP_OK) {
				poco_warning(Logger(), fmt::format("POST {} returned {}: {}", U.getPath(),
												   (int)Res.getStatus(), Response));
				return false;
			}
			return true;
		} catch (const Poco::Exception &E) {
			poco_warning(Logger(), fmt::format("POST {} failed: {}", URL, E.displayText()));
		}
		return false;
	}

	//	--------------------------------------------------------------------------------------
	//	Discovery & keys
	//	--------------------------------------------------------------------------------------

	bool OIDCService::LoadDiscovery() {
		std::lock_guard G(Mutex_);
		if (DiscoveryLoaded_ != 0 && (Utils::Now() - DiscoveryLoaded_) < 24 * 60 * 60)
			return true;

		std::string Body;
		if (!HttpGet(DiscoveryURI_, "", Body))
			return false;
		try {
			auto D = ParseObject(Body);
			auto Iss = D->optValue<std::string>("issuer", "");
			while (!Iss.empty() && Iss.back() == '/')
				Iss.pop_back();
			if (Iss != Issuer_) {
				poco_error(Logger(), fmt::format("Discovery issuer '{}' does not match configured "
												 "issuer '{}'.",
												 Iss, Issuer_));
				return false;
			}
			AuthorizationEndpoint_ = D->optValue<std::string>("authorization_endpoint", "");
			TokenEndpoint_ = D->optValue<std::string>("token_endpoint", "");
			UserInfoEndpoint_ = D->optValue<std::string>("userinfo_endpoint", "");
			JwksURI_ = D->optValue<std::string>("jwks_uri", "");
			if (AuthorizationEndpoint_.empty() || TokenEndpoint_.empty() || JwksURI_.empty()) {
				poco_error(Logger(), "Discovery document is missing required endpoints.");
				return false;
			}
			DiscoveryLoaded_ = Utils::Now();
			return true;
		} catch (const Poco::Exception &E) {
			poco_error(Logger(), fmt::format("Invalid discovery document: {}", E.displayText()));
		}
		return false;
	}

	bool OIDCService::LoadKeys(bool Force) {
		std::lock_guard G(Mutex_);
		if (!LoadDiscovery())
			return false;
		//	never hit the JWKS endpoint more than once a minute
		if (KeysLoaded_ != 0 && (Utils::Now() - KeysLoaded_) < 60)
			return !Keys_.empty();
		if (!Force && KeysLoaded_ != 0 && (Utils::Now() - KeysLoaded_) < 24 * 60 * 60)
			return !Keys_.empty();

		std::string Body;
		if (!HttpGet(JwksURI_, "", Body))
			return false;
		try {
			auto J = ParseObject(Body);
			auto A = J->getArray("keys");
			if (A.isNull())
				return false;
			decltype(Keys_) NewKeys;
			for (std::size_t i = 0; i < A->size(); ++i) {
				auto K = A->getObject((unsigned)i);
				if (K.isNull() || K->optValue<std::string>("kty", "") != "RSA")
					continue;
				auto Use = K->optValue<std::string>("use", "sig");
				if (Use != "sig")
					continue;
				auto Key = RSAKeyFromJWK(K->optValue<std::string>("n", ""),
										 K->optValue<std::string>("e", ""));
				if (Key.isNull())
					continue;
				NewKeys[K->optValue<std::string>("kid", "")] = Key;
			}
			KeysLoaded_ = Utils::Now();
			if (NewKeys.empty()) {
				poco_error(Logger(), "JWKS contains no usable RSA signing keys.");
				return false;
			}
			Keys_.swap(NewKeys);
			poco_information(Logger(), fmt::format("Loaded {} signing key(s) from JWKS.",
												   Keys_.size()));
			return true;
		} catch (const Poco::Exception &E) {
			poco_error(Logger(), fmt::format("Invalid JWKS document: {}", E.displayText()));
		}
		return false;
	}

	Poco::SharedPtr<Poco::Crypto::RSAKey> OIDCService::FindKey(const std::string &Kid) {
		std::lock_guard G(Mutex_);
		auto Lookup = [&]() -> Poco::SharedPtr<Poco::Crypto::RSAKey> {
			if (Kid.empty() && Keys_.size() == 1)
				return Keys_.begin()->second;
			auto It = Keys_.find(Kid);
			if (It == Keys_.end())
				return {};
			return It->second;
		};
		LoadKeys(false);
		auto K = Lookup();
		if (K.isNull() && LoadKeys(true)) //	key rotation: refetch once
			K = Lookup();
		return K;
	}

	//	--------------------------------------------------------------------------------------
	//	Token validation
	//	--------------------------------------------------------------------------------------

	bool OIDCService::ValidateIdToken(const std::string &IdToken,
									  const std::set<std::string> &Audiences,
									  const std::string &Nonce, Poco::JSON::Object::Ptr &Claims) {
		try {
			//	Parse without verifying first, to pick the algorithm and key.
			Poco::JWT::Token Unverified(IdToken);
			if (Unverified.getAlgorithm() != Poco::JWT::Signer::ALGO_RS256) {
				poco_warning(Logger(), fmt::format("Rejected id_token with algorithm '{}'.",
												   Unverified.getAlgorithm()));
				return false;
			}
			auto Kid = Unverified.header().optValue<std::string>("kid", "");
			auto Key = FindKey(Kid);
			if (Key.isNull()) {
				poco_warning(Logger(), fmt::format("No signing key for kid '{}'.", Kid));
				return false;
			}

			Poco::JWT::Signer Signer(Key);
			Signer.setAlgorithms({Poco::JWT::Signer::ALGO_RS256});
			Poco::JWT::Token T;
			if (!Signer.tryVerify(IdToken, T)) {
				poco_warning(Logger(), "id_token signature is invalid.");
				return false;
			}

			auto Iss = T.getIssuer();
			while (!Iss.empty() && Iss.back() == '/')
				Iss.pop_back();
			if (Iss != Issuer_) {
				poco_warning(Logger(), fmt::format("id_token issuer '{}' is not trusted.", Iss));
				return false;
			}

			auto Aud = T.getAudience();
			bool AudOK = std::any_of(Aud.begin(), Aud.end(), [&](const std::string &A) {
				return Audiences.count(A) > 0;
			});
			if (!AudOK) {
				poco_warning(Logger(), "id_token audience is not trusted.");
				return false;
			}
			if (Aud.size() > 1) {
				auto Azp = T.payload().optValue<std::string>("azp", "");
				if (Azp.empty() || Audiences.count(Azp) == 0) {
					poco_warning(Logger(), "id_token azp is not trusted.");
					return false;
				}
			}

			auto Now = Utils::Now();
			if (!T.payload().has("exp")) {
				poco_warning(Logger(), "id_token has no expiry.");
				return false;
			}
			auto Exp = (std::uint64_t)T.getExpiration().epochTime();
			if (Exp + ClockSkew < Now) {
				poco_warning(Logger(), "id_token has expired.");
				return false;
			}
			if (T.payload().has("nbf")) {
				auto Nbf = (std::uint64_t)T.getNotBefore().epochTime();
				if (Nbf > Now + ClockSkew)
					return false;
			}

			if (!Nonce.empty()) {
				auto N = T.payload().optValue<std::string>("nonce", "");
				if (!ConstantTimeEquals(N, Nonce)) {
					poco_warning(Logger(), "id_token nonce mismatch.");
					return false;
				}
			}

			if (T.getSubject().empty()) {
				poco_warning(Logger(), "id_token has no subject.");
				return false;
			}

			Claims = new Poco::JSON::Object(T.payload());
			return true;
		} catch (const Poco::Exception &E) {
			poco_warning(Logger(), fmt::format("id_token rejected: {}", E.displayText()));
		}
		return false;
	}

	bool OIDCService::FetchUserInfo(const std::string &AccessToken,
									Poco::JSON::Object::Ptr &Claims) {
		if (UserInfoEndpoint_.empty() || AccessToken.empty())
			return true; //	nothing to add
		std::string Body;
		if (!HttpGet(UserInfoEndpoint_, AccessToken, Body))
			return false;
		try {
			auto UI = ParseObject(Body);
			//	The userinfo subject must be the subject of the validated id_token.
			if (UI->optValue<std::string>("sub", "") != Claims->optValue<std::string>("sub", "")) {
				poco_warning(Logger(), "userinfo subject does not match id_token subject.");
				return false;
			}
			for (const auto &[k, v] : *UI) {
				if (k == "iss" || k == "aud" || k == "exp" || k == "iat" || k == "nonce")
					continue;
				Claims->set(k, v);
			}
			return true;
		} catch (const Poco::Exception &E) {
			poco_warning(Logger(), fmt::format("Invalid userinfo response: {}", E.displayText()));
		}
		return false;
	}

	bool OIDCService::RedeemAuthorizationCode(const std::string &Code, const std::string &Verifier,
											  std::string &IdToken, std::string &AccessToken) {
		std::string Body;
		if (!HttpPostForm(TokenEndpoint_,
						  {{"grant_type", "authorization_code"},
						   {"code", Code},
						   {"redirect_uri", RedirectURI_},
						   {"client_id", ClientId_},
						   {"code_verifier", Verifier}},
						  Body))
			return false;
		try {
			auto R = ParseObject(Body);
			IdToken = R->optValue<std::string>("id_token", "");
			AccessToken = R->optValue<std::string>("access_token", "");
			return !IdToken.empty();
		} catch (const Poco::Exception &E) {
			poco_warning(Logger(), fmt::format("Invalid token response: {}", E.displayText()));
		}
		return false;
	}

	//	--------------------------------------------------------------------------------------
	//	User mapping
	//	--------------------------------------------------------------------------------------

	SecurityObjects::USER_ROLE OIDCService::MapRole(const Poco::JSON::Object::Ptr &Claims,
													bool &Matched) {
		Matched = false;
		auto Entitlements = ClaimValues(Claims, "eduperson_entitlement");
		for (const auto &[Role, Wanted] : RoleMap_) {
			for (const auto &E : Entitlements) {
				if (Wanted.count(E)) {
					Matched = true;
					return Role;
				}
			}
		}
		if (!DefaultRole_.empty())
			return SecurityObjects::UserTypeFromString(DefaultRole_);
		return SecurityObjects::UNKNOWN;
	}

	bool OIDCService::ResolveUser(const Poco::JSON::Object::Ptr &Claims,
								  SecurityObjects::UserInfo &User, RESTAPI::Errors::msg &Error) {
		auto Sub = Claims->optValue<std::string>("sub", "");
		auto Email = Poco::toLower(ClaimString(Claims, "email"));

		if (!AllowedOrganizations_.empty()) {
			auto Org = Poco::toLower(ClaimString(Claims, "schac_home_organization"));
			bool OK = std::any_of(AllowedOrganizations_.begin(), AllowedOrganizations_.end(),
								  [&](const std::string &A) { return Poco::toLower(A) == Org; });
			if (!OK) {
				poco_warning(Logger(),
							 fmt::format("OIDC login refused for organization '{}'.", Org));
				Error = RESTAPI::Errors::OIDC_ORG_NOT_ALLOWED;
				return false;
			}
		}

		bool RoleMatched = false;
		auto Role = MapRole(Claims, RoleMatched);

		auto &DB = StorageService()->UserDB();
		bool Found = DB.GetRecord("oauthUserInfo", Sub, User) && User.oauthType == OAUTH_TYPE;

		if (!Found && LinkByEmail_ && !Email.empty() && DB.GetUserByEmail(Email, User)) {
			if (User.oauthType == OAUTH_TYPE && User.oauthUserInfo != Sub) {
				poco_warning(Logger(), fmt::format("User {} is linked to another OIDC subject.",
												   Email));
				Error = RESTAPI::Errors::OIDC_IDENTITY_CONFLICT;
				return false;
			}
			User.oauthType = OAUTH_TYPE;
			User.oauthUserInfo = Sub;
			User.modified = Utils::Now();
			DB.UpdateUserInfo(AUTHENTICATION_SYSTEM, User.id, User);
			poco_information(Logger(), fmt::format("Linked user {} to OIDC subject.", Email));
			Found = true;
		}

		if (!Found) {
			if (Email.empty() || !Utils::ValidEMailAddress(Email)) {
				Error = RESTAPI::Errors::OIDC_NO_EMAIL;
				return false;
			}
			if (Role == SecurityObjects::UNKNOWN) {
				poco_warning(Logger(), fmt::format("No role for new OIDC user {}.", Email));
				Error = RESTAPI::Errors::OIDC_NO_ROLE;
				return false;
			}
			SecurityObjects::UserInfo NewUser;
			NewUser.email = Email;
			NewUser.name = ClaimString(Claims, "name");
			if (NewUser.name.empty()) {
				NewUser.name = Poco::trim(ClaimString(Claims, "given_name") + " " +
										  ClaimString(Claims, "family_name"));
			}
			if (NewUser.name.empty())
				NewUser.name = Email;
			NewUser.description = "Created by OIDC login (" + Issuer_ + ")";
			NewUser.userRole = Role;
			NewUser.owner = UserOwner_;
			NewUser.validated = true;
			NewUser.validationDate = Utils::Now();
			NewUser.waitingForEmailCheck = false;
			NewUser.changePassword = false;
			NewUser.userTypeProprietaryInfo.mfa.enabled = false;
			NewUser.oauthType = OAUTH_TYPE;
			NewUser.oauthUserInfo = Sub;
			NewUser.modified = Utils::Now();
			if (!DB.CreateUser(AUTHENTICATION_SYSTEM, NewUser)) {
				poco_error(Logger(), fmt::format("Could not create OIDC user {}.", Email));
				Error = RESTAPI::Errors::INTERNAL_ERROR;
				return false;
			}
			if (!DB.GetUserByEmail(Email, User)) {
				Error = RESTAPI::Errors::INTERNAL_ERROR;
				return false;
			}
			poco_information(Logger(),
							 fmt::format("Created OIDC user {} with role {}.", Email,
										 SecurityObjects::UserTypeToString(Role)));
			return true;
		}

		//	Existing user: keep the role in sync with the IdP, but only when an entitlement
		//	explicitly maps to a role, and never touch ROOT accounts.
		if (RoleSync_ && RoleMatched && User.userRole != SecurityObjects::ROOT &&
			User.userRole != Role) {
			poco_information(Logger(),
							 fmt::format("Updating role of {} from {} to {}.", User.email,
										 SecurityObjects::UserTypeToString(User.userRole),
										 SecurityObjects::UserTypeToString(Role)));
			User.userRole = Role;
			User.modified = Utils::Now();
			DB.UpdateUserInfo(AUTHENTICATION_SYSTEM, User.id, User);
		}
		return true;
	}

	bool OIDCService::IssueToken(SecurityObjects::UserInfo &User,
								 SecurityObjects::UserInfoAndPolicy &UInfo,
								 RESTAPI::Errors::msg &Error) {
		if (User.suspended || User.blackListed) {
			Error = RESTAPI::Errors::ACCOUNT_SUSPENDED;
			return false;
		}
		UInfo.userinfo = User;
		AuthService()->AuthorizeExternal(UInfo);
		return true;
	}

	//	--------------------------------------------------------------------------------------
	//	Redirect flow
	//	--------------------------------------------------------------------------------------

	bool OIDCService::IsAllowedReturnTo(const std::string &URL) const {
		try {
			Poco::URI U(URL);
			if (U.getScheme() != "https" && !(AllowInsecure_ && U.getScheme() == "http"))
				return false;
			for (const auto &A : AllowedUIs_) {
				Poco::URI Allowed(A);
				if (Poco::icompare(U.getScheme(), Allowed.getScheme()) == 0 &&
					Poco::icompare(U.getHost(), Allowed.getHost()) == 0 &&
					U.getPort() == Allowed.getPort())
					return true;
			}
		} catch (...) {
		}
		return false;
	}

	void OIDCService::ExpireEntries() {
		auto Now = Utils::Now();
		for (auto It = PendingLogins_.begin(); It != PendingLogins_.end();) {
			if (Now - It->second.Created > PendingLoginTTL)
				It = PendingLogins_.erase(It);
			else
				++It;
		}
		for (auto It = LoginCodes_.begin(); It != LoginCodes_.end();) {
			if (Now - It->second.Created > LoginCodeTTL)
				It = LoginCodes_.erase(It);
			else
				++It;
		}
	}

	std::string OIDCService::UIErrorRedirect(const std::string &ReturnTo,
											 const std::string &Reason) const {
		auto Target = ReturnTo.empty() ? MicroServiceGetUIURI() : ReturnTo;
		return WithQuery(Target, "oidc_error", Reason);
	}

	bool OIDCService::BuildAuthorizeRedirect(const std::string &ReturnToIn, std::string &RedirectURL,
											 RESTAPI::Errors::msg &Error) {
		if (!Enabled_) {
			Error = RESTAPI::Errors::OIDC_DISABLED;
			return false;
		}
		auto ReturnTo = ReturnToIn.empty() ? MicroServiceGetUIURI() : ReturnToIn;
		if (!IsAllowedReturnTo(ReturnTo)) {
			Error = RESTAPI::Errors::OIDC_INVALID_RETURN_URI;
			return false;
		}
		if (!LoadDiscovery()) {
			Error = RESTAPI::Errors::OIDC_IDP_UNREACHABLE;
			return false;
		}

		PendingLogin P;
		P.Nonce = RandomToken();
		P.Verifier = RandomToken(48);
		P.ReturnTo = ReturnTo;
		P.Created = Utils::Now();
		auto State = RandomToken();

		{
			std::lock_guard G(Mutex_);
			ExpireEntries();
			if (PendingLogins_.size() >= MaxPending) {
				Error = RESTAPI::Errors::RATE_LIMIT_EXCEEDED;
				return false;
			}
			PendingLogins_[State] = P;
		}

		Poco::URI U(AuthorizationEndpoint_);
		U.addQueryParameter("response_type", "code");
		U.addQueryParameter("client_id", ClientId_);
		U.addQueryParameter("redirect_uri", RedirectURI_);
		U.addQueryParameter("scope", Scopes_);
		U.addQueryParameter("state", State);
		U.addQueryParameter("nonce", P.Nonce);
		U.addQueryParameter("code_challenge", PkceChallenge(P.Verifier));
		U.addQueryParameter("code_challenge_method", "S256");
		RedirectURL = U.toString();
		return true;
	}

	void OIDCService::HandleCallback(const std::string &Code, const std::string &State,
									 const std::string &IdPError, std::string &RedirectURL) {
		PendingLogin P;
		bool Known = false;
		{
			std::lock_guard G(Mutex_);
			ExpireEntries();
			auto It = PendingLogins_.find(State);
			if (It != PendingLogins_.end()) {
				P = It->second;
				PendingLogins_.erase(It); //	single use
				Known = true;
			}
		}

		if (!Enabled_) {
			RedirectURL = UIErrorRedirect("", "disabled");
			return;
		}
		if (!Known) {
			RedirectURL = UIErrorRedirect("", "invalid_state");
			return;
		}
		if (!IdPError.empty()) {
			poco_information(Logger(), fmt::format("IdP returned error '{}'.", IdPError));
			RedirectURL = UIErrorRedirect(P.ReturnTo, "idp_" + IdPError);
			return;
		}
		if (Code.empty()) {
			RedirectURL = UIErrorRedirect(P.ReturnTo, "missing_code");
			return;
		}

		std::string IdToken, AccessToken;
		if (!RedeemAuthorizationCode(Code, P.Verifier, IdToken, AccessToken)) {
			RedirectURL = UIErrorRedirect(P.ReturnTo, "token_exchange_failed");
			return;
		}

		Poco::JSON::Object::Ptr Claims;
		if (!ValidateIdToken(IdToken, {ClientId_}, P.Nonce, Claims)) {
			RedirectURL = UIErrorRedirect(P.ReturnTo, "invalid_id_token");
			return;
		}
		if (!FetchUserInfo(AccessToken, Claims)) {
			RedirectURL = UIErrorRedirect(P.ReturnTo, "userinfo_failed");
			return;
		}

		SecurityObjects::UserInfo User;
		RESTAPI::Errors::msg Error{RESTAPI::Errors::SUCCESS};
		if (!ResolveUser(Claims, User, Error)) {
			RedirectURL = UIErrorRedirect(P.ReturnTo, std::to_string(Error.err_num));
			return;
		}
		if (User.suspended || User.blackListed) {
			RedirectURL = UIErrorRedirect(
				P.ReturnTo, std::to_string(RESTAPI::Errors::ACCOUNT_SUSPENDED.err_num));
			return;
		}

		auto LoginCodeValue = RandomToken();
		{
			std::lock_guard G(Mutex_);
			LoginCodes_[LoginCodeValue] = LoginCode{User.id, Utils::Now()};
		}
		poco_information(Logger(), fmt::format("OIDC login for {} completed.", User.email));
		RedirectURL = WithQuery(P.ReturnTo, "oidc_code", LoginCodeValue);
	}

	bool OIDCService::RedeemLoginCode(const std::string &Code,
									  SecurityObjects::UserInfoAndPolicy &UInfo,
									  RESTAPI::Errors::msg &Error) {
		if (!Enabled_) {
			Error = RESTAPI::Errors::OIDC_DISABLED;
			return false;
		}
		std::string UserId;
		{
			std::lock_guard G(Mutex_);
			ExpireEntries();
			auto It = LoginCodes_.find(Code);
			if (It == LoginCodes_.end()) {
				Error = RESTAPI::Errors::OIDC_CODE_INVALID;
				return false;
			}
			UserId = It->second.UserId;
			LoginCodes_.erase(It); //	single use
		}
		SecurityObjects::UserInfo User;
		if (!StorageService()->UserDB().GetUserById(UserId, User)) {
			Error = RESTAPI::Errors::OIDC_CODE_INVALID;
			return false;
		}
		return IssueToken(User, UInfo, Error);
	}

	//	--------------------------------------------------------------------------------------
	//	Token exchange (RFC 8693)
	//	--------------------------------------------------------------------------------------

	bool OIDCService::ExchangeIdToken(const std::string &IdToken, const std::string &AccessToken,
									  const std::string &ClientSecret,
									  SecurityObjects::UserInfoAndPolicy &UInfo,
									  RESTAPI::Errors::msg &Error) {
		if (!Enabled_ || ExchangeSecret_.empty() || ExchangeAudiences_.empty()) {
			Error = RESTAPI::Errors::OIDC_DISABLED;
			return false;
		}
		if (!ConstantTimeEquals(ClientSecret, ExchangeSecret_)) {
			Error = RESTAPI::Errors::INVALID_CREDENTIALS;
			return false;
		}
		Poco::JSON::Object::Ptr Claims;
		if (!ValidateIdToken(IdToken, ExchangeAudiences_, "", Claims)) {
			Error = RESTAPI::Errors::OIDC_TOKEN_INVALID;
			return false;
		}
		if (!FetchUserInfo(AccessToken, Claims)) {
			Error = RESTAPI::Errors::OIDC_TOKEN_INVALID;
			return false;
		}
		SecurityObjects::UserInfo User;
		if (!ResolveUser(Claims, User, Error))
			return false;
		return IssueToken(User, UInfo, Error);
	}

} // namespace OpenWifi
