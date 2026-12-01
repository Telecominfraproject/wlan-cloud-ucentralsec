//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//
//	Browser entry points of the OIDC (SURFconext) redirect flow. Public, external router only.
//

#pragma once
#include "framework/RESTAPI_Handler.h"

namespace OpenWifi {
	class RESTAPI_oidc_handler : public RESTAPIHandler {
	  public:
		RESTAPI_oidc_handler(const RESTAPIHandler::BindingMap &bindings, Poco::Logger &L,
							 RESTAPI_GenericServerAccounting &Server, uint64_t TransactionId,
							 bool Internal)
			: RESTAPIHandler(bindings, L,
							 std::vector<std::string>{Poco::Net::HTTPRequest::HTTP_GET,
													  Poco::Net::HTTPRequest::HTTP_OPTIONS},
							 Server, TransactionId, Internal, false, true,
							 RateLimit{.Interval = 1000, .MaxCalls = 10}) {}
		static auto PathName() {
			return std::list<std::string>{"/api/v1/oidc/{action}"};
		};
		void DoGet() final;
		void DoPost() final{};
		void DoDelete() final{};
		void DoPut() final{};

	  private:
		void Redirect(const std::string &URL);
	};
} // namespace OpenWifi
