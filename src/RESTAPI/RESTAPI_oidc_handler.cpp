//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//

#include "RESTAPI_oidc_handler.h"
#include "OIDCService.h"

namespace OpenWifi {

	void RESTAPI_oidc_handler::Redirect(const std::string &URL) {
		Response->setStatus(Poco::Net::HTTPResponse::HTTP_FOUND);
		SetCommonHeaders(true);
		Response->setChunkedTransferEncoding(false);
		Response->setContentType("text/plain");
		Response->set("Location", URL);
		Response->set("Cache-Control", "no-store");
		Response->setContentLength(0);
		Response->send();
	}

	void RESTAPI_oidc_handler::DoGet() {
		auto Action = GetBinding("action", "");

		if (Action == "login") {
			std::string URL;
			RESTAPI::Errors::msg Error{RESTAPI::Errors::SUCCESS};
			if (!OIDCService()->BuildAuthorizeRedirect(GetParameter("returnTo", ""), URL, Error)) {
				if (Error.err_num == RESTAPI::Errors::OIDC_INVALID_RETURN_URI.err_num)
					return BadRequest(Error);
				return UnAuthorized(Error);
			}
			return Redirect(URL);
		}

		if (Action == "callback") {
			std::string URL;
			OIDCService()->HandleCallback(GetParameter("code", ""), GetParameter("state", ""),
										  GetParameter("error", ""), URL);
			return Redirect(URL);
		}

		return NotFound();
	}

} // namespace OpenWifi
