//=====================================================================================
//
//	DCSLinks.js
//
//	Addresses of the DCS services outside of ots (Grafana, archive engine status page),
//	shared by the DCS monitoring pages. They depend on how the page was opened:
//		- from a Mu2e gateway (e.g., by the shifter, https://mu2egateway02.fnal.gov:<port>):
//			through the HTTPS proxy of that gateway
//		- from localhost (through the ssh tunnels of the user): the tunnel ports
//		- else: directly on the DCS host
//
//	Example usage:
//
//		var url = DCSLinks.GRAFANA_URL + "dfg2k0w6k5n280b/mc-2-hall";
//		if (DCSLinks.ARCHIVE_ENGINE_URL) ... //empty if not reachable from where the page was opened
//
//=====================================================================================

var DCSLinks = DCSLinks || {}; //define DCSLinks namespace

DCSLinks.DCS_HOST = "mu2e-dcs-01.fnal.gov"; //runs Grafana and the archive engine

//ports of the HTTPS proxy of the Mu2e gateways, 0 if the service has none (yet)
DCSLinks.GATEWAY_GRAFANA_PORT = 8448; 			//to DCS_HOST:3000
DCSLinks.GATEWAY_ARCHIVE_ENGINE_PORT = 0; 		//to DCS_HOST:4812

DCSLinks.PAGE_HOST = window.location.hostname;
DCSLinks.FROM_GATEWAY = /^mu2egateway0[12]\.fnal\.gov$/.test(DCSLinks.PAGE_HOST);
DCSLinks.FROM_LOCALHOST = DCSLinks.PAGE_HOST == "localhost" || DCSLinks.PAGE_HOST == "127.0.0.1";

//=====================================================================================
//DCSLinks.serviceBase ~~
//	returns the base address (protocol, host and port) of a DCS service listening on
//	DCS_HOST:port, or "" if it is not reachable from where this page was opened
DCSLinks.serviceBase = function (port, gatewayPort) {
    if (DCSLinks.FROM_GATEWAY)
        return gatewayPort ? "https://" + DCSLinks.PAGE_HOST + ":" + gatewayPort : "";
    return "http://" + (DCSLinks.FROM_LOCALHOST ? "localhost" : DCSLinks.DCS_HOST) + ":" + port;
}; //end DCSLinks.serviceBase()

DCSLinks.GRAFANA_BASE = DCSLinks.serviceBase(3000, DCSLinks.GATEWAY_GRAFANA_PORT);
DCSLinks.GRAFANA_URL = DCSLinks.GRAFANA_BASE + "/d/"; 					//dashboards
DCSLinks.GRAFANA_FOLDER_URL = DCSLinks.GRAFANA_BASE + "/dashboards/f/"; 	//folders of dashboards

DCSLinks.ARCHIVE_ENGINE_URL = DCSLinks.serviceBase(4812, DCSLinks.GATEWAY_ARCHIVE_ENGINE_PORT);
if (DCSLinks.ARCHIVE_ENGINE_URL) DCSLinks.ARCHIVE_ENGINE_URL += "/main";
