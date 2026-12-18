#include "ipc365_common.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static pthread_t g_wsd_thread;

static int send_soap(int sock, const char *xml) {
    char hdr[384];
    size_t len = strlen(xml);
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/soap+xml; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n", len);
    send(sock, hdr, (size_t)hlen, MSG_NOSIGNAL);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sock, xml + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    return 0;
}

static int parse_xml_attr_double(const char *xml, const char *attr, double *out) {
    char pat[32];
    snprintf(pat, sizeof(pat), "%s=\"", attr);
    const char *p = strstr(xml, pat);
    if (!p) {
        snprintf(pat, sizeof(pat), "%s='", attr);
        p = strstr(xml, pat);
    }
    if (!p) return 0;
    p += strlen(pat);
    *out = atof(p);
    return 1;
}

static int extract_xml_tag(const char *xml, const char *tag, char *out, size_t cap) {
    const char *p = strstr(xml, tag);
    if (!p) return 0;
    p = strchr(p, '>');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    size_t i = 0;
    while (*p && *p != '<' && i + 1 < cap) {
        if (*p != '\r' && *p != '\n') out[i++] = *p;
        p++;
    }
    out[i] = '\0';
    return i > 0;
}

int onvif_handle_http(int sock, const char *path, const char *body, const char *host_hdr) {
    if (!path) path = "/onvif/device_service";
    hw_status_t st;
    hw_read_status(&st);

    cfw_config_t c;
    pthread_mutex_lock(&g_cfg_lock);
    c = g_cfg;
    pthread_mutex_unlock(&g_cfg_lock);

    char ip[64];
    if (host_hdr && host_hdr[0]) {
        snprintf(ip, sizeof(ip), "%.60s", host_hdr);
        char *col = strchr(ip, ':');
        if (col) *col = '\0';
    } else if (st.ip_addr[0]) {
        snprintf(ip, sizeof(ip), "%s", st.ip_addr);
    } else {
        snprintf(ip, sizeof(ip), "192.168.3.23");
    }

    char base_url[128];
    if (c.http_port == 80) snprintf(base_url, sizeof(base_url), "http://%s", ip);
    else snprintf(base_url, sizeof(base_url), "http://%s:%d", ip, c.http_port);

    char *resp = (char *)malloc(12288);
    if (!resp) return -1;

    if (strstr(body, "GetSystemDateAndTime")) {
        time_t now = time(NULL);
        struct tm g;
        gmtime_r(&now, &g);
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tds:GetSystemDateAndTimeResponse><tds:SystemDateAndTime>"
            "<tt:DateTimeType>NTP</tt:DateTimeType><tt:DaylightSavings>false</tt:DaylightSavings>"
            "<tt:TimeZone><tt:TZ>UTC0</tt:TZ></tt:TimeZone>"
            "<tt:UTCDateTime><tt:Time><tt:Hour>%d</tt:Hour><tt:Minute>%d</tt:Minute><tt:Second>%d</tt:Second></tt:Time>"
            "<tt:Date><tt:Year>%d</tt:Year><tt:Month>%d</tt:Month><tt:Day>%d</tt:Day></tt:Date></tt:UTCDateTime>"
            "<tt:LocalDateTime><tt:Time><tt:Hour>%d</tt:Hour><tt:Minute>%d</tt:Minute><tt:Second>%d</tt:Second></tt:Time>"
            "<tt:Date><tt:Year>%d</tt:Year><tt:Month>%d</tt:Month><tt:Day>%d</tt:Day></tt:Date></tt:LocalDateTime>"
            "</tds:SystemDateAndTime></tds:GetSystemDateAndTimeResponse></s:Body></s:Envelope>",
            g.tm_hour, g.tm_min, g.tm_sec, g.tm_year + 1900, g.tm_mon + 1, g.tm_mday,
            g.tm_hour, g.tm_min, g.tm_sec, g.tm_year + 1900, g.tm_mon + 1, g.tm_mday);
    } else if (strstr(body, "GetHostname")) {
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tds:GetHostnameResponse><tds:HostnameInformation>"
            "<tt:FromDHCP>false</tt:FromDHCP><tt:Name>ipc365-cfw</tt:Name>"
            "</tds:HostnameInformation></tds:GetHostnameResponse></s:Body></s:Envelope>");
    } else if (strstr(body, "GetNetworkInterfaces")) {
        const char *mac = st.mac_addr[0] ? st.mac_addr : "00:11:22:33:44:55";
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tds:GetNetworkInterfacesResponse><tds:NetworkInterfaces token=\"wlan0\">"
            "<tt:Enabled>true</tt:Enabled>"
            "<tt:Info><tt:Name>wlan0</tt:Name><tt:HwAddress>%s</tt:HwAddress><tt:MTU>1500</tt:MTU></tt:Info>"
            "<tt:IPv4><tt:Enabled>true</tt:Enabled><tt:Config>"
            "<tt:Manual><tt:Address>%s</tt:Address><tt:PrefixLength>24</tt:PrefixLength></tt:Manual>"
            "<tt:DHCP>true</tt:DHCP></tt:Config></tt:IPv4>"
            "</tds:NetworkInterfaces></tds:GetNetworkInterfacesResponse></s:Body></s:Envelope>",
            mac, ip);
    } else if (strstr(body, "GetDeviceInformation")) {
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\">"
            "<s:Body><tds:GetDeviceInformationResponse>"
            "<tds:Manufacturer>IPC365-CFW by pedruhb</tds:Manufacturer>"
            "<tds:Model>Allwinner V851SE 3-Lens</tds:Model>"
            "<tds:FirmwareVersion>%s</tds:FirmwareVersion>"
            "<tds:SerialNumber>%s</tds:SerialNumber>"
            "<tds:HardwareId>PC305-B10Y15</tds:HardwareId>"
            "</tds:GetDeviceInformationResponse></s:Body></s:Envelope>",
            CFW_VERSION, st.mac_addr[0] ? st.mac_addr : "V851SE-001");
    } else if (strstr(body, "GetServiceCapabilities")) {
        if (strstr(path, "ptz")) {
            snprintf(resp, 12288,
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
                "<s:Body><tptz:GetServiceCapabilitiesResponse><tptz:Capabilities EFlip=\"false\" Reverse=\"false\" GetCompatibleConfigurations=\"false\" MoveStatus=\"true\" StatusPosition=\"true\"/></tptz:GetServiceCapabilitiesResponse></s:Body></s:Envelope>");
        } else if (strstr(path, "media")) {
            snprintf(resp, 12288,
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\">"
                "<s:Body><trt:GetServiceCapabilitiesResponse><trt:Capabilities SnapshotUri=\"false\" Rotation=\"false\" VideoSourceMode=\"false\" OSD=\"false\">"
                "<trt:ProfileCapabilities MaximumNumberOfProfiles=\"3\"/>"
                "<trt:StreamingCapabilities RTPMulticast=\"false\" RTP_TCP=\"true\" RTP_RTSP_TCP=\"true\"/>"
                "</trt:Capabilities></trt:GetServiceCapabilitiesResponse></s:Body></s:Envelope>");
        } else {
            snprintf(resp, 12288,
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\">"
                "<s:Body><tds:GetServiceCapabilitiesResponse><tds:Capabilities>"
                "<tds:Network IPFilter=\"false\" ZeroConfiguration=\"false\" IPVersion6=\"false\" DynDNS=\"false\"/>"
                "<tds:System DiscoveryResolve=\"false\" DiscoveryBye=\"false\" RemoteDiscovery=\"false\" SystemBackup=\"false\" SystemLogging=\"false\" FirmwareUpgrade=\"false\"/>"
                "</tds:Capabilities></tds:GetServiceCapabilitiesResponse></s:Body></s:Envelope>");
        }
    } else if (strstr(body, "GetCapabilities")) {
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tds:GetCapabilitiesResponse><tds:Capabilities>"
            "<tt:Device><tt:XAddr>%s/onvif/device_service</tt:XAddr>"
            "<tt:System><tt:DiscoveryResolve>false</tt:DiscoveryResolve><tt:DiscoveryBye>false</tt:DiscoveryBye>"
            "<tt:RemoteDiscovery>false</tt:RemoteDiscovery><tt:SystemBackup>false</tt:SystemBackup>"
            "<tt:FirmwareUpgrade>false</tt:FirmwareUpgrade><tt:SupportedVersions><tt:Major>2</tt:Major><tt:Minor>40</tt:Minor></tt:SupportedVersions></tt:System></tt:Device>"
            "<tt:Media><tt:XAddr>%s/onvif/media_service</tt:XAddr>"
            "<tt:StreamingCapabilities><tt:RTPMulticast>false</tt:RTPMulticast><tt:RTP_TCP>true</tt:RTP_TCP><tt:RTP_RTSP_TCP>true</tt:RTP_RTSP_TCP></tt:StreamingCapabilities></tt:Media>"
            "<tt:PTZ><tt:XAddr>%s/onvif/ptz_service</tt:XAddr></tt:PTZ>"
            "</tds:Capabilities></tds:GetCapabilitiesResponse></s:Body></s:Envelope>",
            base_url, base_url, base_url);
    } else if (strstr(body, "GetServices")) {
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tds:GetServicesResponse>"
            "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/device/wsdl</tds:Namespace><tds:XAddr>%s/onvif/device_service</tds:XAddr><tds:Version><tt:Major>2</tt:Major><tt:Minor>40</tt:Minor></tds:Version></tds:Service>"
            "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/media/wsdl</tds:Namespace><tds:XAddr>%s/onvif/media_service</tds:XAddr><tds:Version><tt:Major>2</tt:Major><tt:Minor>40</tt:Minor></tds:Version></tds:Service>"
            "<tds:Service><tds:Namespace>http://www.onvif.org/ver20/ptz/wsdl</tds:Namespace><tds:XAddr>%s/onvif/ptz_service</tds:XAddr><tds:Version><tt:Major>2</tt:Major><tt:Minor>40</tt:Minor></tds:Version></tds:Service>"
            "</tds:GetServicesResponse></s:Body></s:Envelope>",
            base_url, base_url, base_url);
    } else if (strstr(body, "GetScopes")) {
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tds:GetScopesResponse>"
            "<tds:Scopes><tt:ScopeDef>Fixed</tt:ScopeDef><tt:ScopeItem>onvif://www.onvif.org/type/video_encoder</tt:ScopeItem></tds:Scopes>"
            "<tds:Scopes><tt:ScopeDef>Fixed</tt:ScopeDef><tt:ScopeItem>onvif://www.onvif.org/type/ptz</tt:ScopeItem></tds:Scopes>"
            "<tds:Scopes><tt:ScopeDef>Fixed</tt:ScopeDef><tt:ScopeItem>onvif://www.onvif.org/Profile/Streaming</tt:ScopeItem></tds:Scopes>"
            "<tds:Scopes><tt:ScopeDef>Fixed</tt:ScopeDef><tt:ScopeItem>onvif://www.onvif.org/name/IPC365-3Lens</tt:ScopeItem></tds:Scopes>"
            "</tds:GetScopesResponse></s:Body></s:Envelope>");
    } else if (strstr(body, "GetVideoSources")) {
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><trt:GetVideoSourcesResponse>"
            "<trt:VideoSources token=\"VSRC_0\"><tt:Framerate>15</tt:Framerate><tt:Resolution><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height></tt:Resolution></trt:VideoSources>"
            "<trt:VideoSources token=\"VSRC_1\"><tt:Framerate>15</tt:Framerate><tt:Resolution><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height></tt:Resolution></trt:VideoSources>"
            "<trt:VideoSources token=\"VSRC_2\"><tt:Framerate>15</tt:Framerate><tt:Resolution><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height></tt:Resolution></trt:VideoSources>"
            "</trt:GetVideoSourcesResponse></s:Body></s:Envelope>");
    } else if (strstr(body, "GetProfiles") || strstr(body, "GetProfile")) {
        /* Expose all 3 lenses as ONVIF Media Profiles; Profile_cam0 includes PTZConfiguration */
        int single = (strstr(body, "GetProfiles") == NULL);
        int req_ch = 0;
        if (single) {
            if (strstr(body, "cam1")) req_ch = 1;
            else if (strstr(body, "cam2")) req_ch = 2;
        }
        char profiles[8192];
        size_t pos = 0;
        const char *names[3] = { "Lente_1_PTZ", "Lente_2_Fixa", "Lente_3_Fixa" };
        const char *mcast = "<tt:Multicast><tt:Address><tt:Type>IPv4</tt:Type><tt:IPv4Address>0.0.0.0</tt:IPv4Address></tt:Address><tt:Port>0</tt:Port><tt:TTL>0</tt:TTL><tt:AutoStart>false</tt:AutoStart></tt:Multicast>";
        for (int i = 0; i < 3; i++) {
            if (single && i != req_ch) continue;
            const char *tag = single ? "trt:Profile" : "trt:Profiles";
            pos += (size_t)snprintf(profiles + pos, sizeof(profiles) - pos,
                "<%s token=\"Profile_cam%d\" fixed=\"true\">"
                "<tt:Name>%s</tt:Name>"
                "<tt:VideoSourceConfiguration token=\"VSC_%d\"><tt:Name>VSC_%d</tt:Name><tt:UseCount>1</tt:UseCount>"
                "<tt:SourceToken>VSRC_%d</tt:SourceToken><tt:Bounds x=\"0\" y=\"0\" width=\"1920\" height=\"1080\"/></tt:VideoSourceConfiguration>"
                "<tt:AudioSourceConfiguration token=\"ASC_0\"><tt:Name>Mic</tt:Name><tt:UseCount>3</tt:UseCount><tt:SourceToken>ASRC_0</tt:SourceToken></tt:AudioSourceConfiguration>"
                "<tt:VideoEncoderConfiguration token=\"VEC_%d\"><tt:Name>H264_cam%d</tt:Name><tt:UseCount>1</tt:UseCount>"
                "<tt:Encoding>H264</tt:Encoding><tt:Resolution><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height></tt:Resolution>"
                "<tt:Quality>5</tt:Quality><tt:RateControl><tt:FrameRateLimit>15</tt:FrameRateLimit><tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>1024</tt:BitrateLimit></tt:RateControl>"
                "<tt:H264><tt:GovLength>30</tt:GovLength><tt:H264Profile>Main</tt:H264Profile></tt:H264>"
                "%s<tt:SessionTimeout>PT60S</tt:SessionTimeout></tt:VideoEncoderConfiguration>"
                "<tt:AudioEncoderConfiguration token=\"AEC_%d\"><tt:Name>PCMA</tt:Name><tt:UseCount>1</tt:UseCount>"
                "<tt:Encoding>G711</tt:Encoding><tt:Bitrate>64</tt:Bitrate><tt:SampleRate>8</tt:SampleRate>"
                "%s<tt:SessionTimeout>PT60S</tt:SessionTimeout></tt:AudioEncoderConfiguration>"
                "%s</%s>",
                tag, i, names[i], i, i, i, i, i, mcast, i, mcast,
                (i == 0) ?
                "<tt:PTZConfiguration token=\"PTZCfg_0\"><tt:Name>PTZ_SPI</tt:Name><tt:UseCount>1</tt:UseCount>"
                "<tt:NodeToken>PTZNode_0</tt:NodeToken>"
                "<tt:DefaultContinuousPanTiltVelocitySpace>http://www.onvif.org/ver10/tptz/PanTiltSpaces/VelocityGenericSpace</tt:DefaultContinuousPanTiltVelocitySpace>"
                "<tt:DefaultRelativePanTiltTranslationSpace>http://www.onvif.org/ver10/tptz/PanTiltSpaces/TranslationGenericSpace</tt:DefaultRelativePanTiltTranslationSpace>"
                "<tt:DefaultPTZSpeed><tt:PanTilt x=\"0.5\" y=\"0.5\"/></tt:DefaultPTZSpeed>"
                "<tt:DefaultPTZTimeout>PT4S</tt:DefaultPTZTimeout></tt:PTZConfiguration>" : "",
                tag);
        }
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><trt:%s>%s</trt:%s></s:Body></s:Envelope>",
            single ? "GetProfileResponse" : "GetProfilesResponse",
            profiles,
            single ? "GetProfileResponse" : "GetProfilesResponse");
    } else if (strstr(body, "GetSnapshotUri")) {
        int ch = 0;
        if (strstr(body, "cam1") || strstr(body, "Profile_1")) ch = 1;
        else if (strstr(body, "cam2") || strstr(body, "Profile_2")) ch = 2;
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><trt:GetSnapshotUriResponse><trt:MediaUri>"
            "<tt:Uri>%s/snapshot/cam%d.h264</tt:Uri>"
            "<tt:InvalidAfterConnect>false</tt:InvalidAfterConnect>"
            "<tt:InvalidAfterReboot>false</tt:InvalidAfterReboot>"
            "<tt:Timeout>PT60S</tt:Timeout>"
            "</trt:MediaUri></trt:GetSnapshotUriResponse></s:Body></s:Envelope>",
            base_url, ch);
    } else if (strstr(body, "GetStreamUri")) {
        int ch = 0;
        if (strstr(body, "cam1") || strstr(body, "Profile_1")) ch = 1;
        else if (strstr(body, "cam2") || strstr(body, "Profile_2")) ch = 2;
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><trt:GetStreamUriResponse><trt:MediaUri>"
            "<tt:Uri>rtsp://%s:%d/cam%d</tt:Uri>"
            "<tt:InvalidAfterConnect>false</tt:InvalidAfterConnect>"
            "<tt:InvalidAfterReboot>false</tt:InvalidAfterReboot>"
            "<tt:Timeout>PT60S</tt:Timeout>"
            "</trt:MediaUri></trt:GetStreamUriResponse></s:Body></s:Envelope>",
            ip, c.rtsp_port, ch);
    } else if (strstr(body, "ContinuousMove") || strstr(body, "RelativeMove")) {
        int is_cont = (strstr(body, "ContinuousMove") != NULL);
        double vx = 0.0, vy = 0.0;
        const char *pt = strstr(body, "PanTilt");
        if (pt) {
            parse_xml_attr_double(pt, "x", &vx);
            parse_xml_attr_double(pt, "y", &vy);
        }
        const char *dir = "stop";
        double mag = 0.5;
        if (fabs(vx) >= fabs(vy) && fabs(vx) > 0.05) {
            dir = (vx > 0) ? "right" : "left";
            mag = fabs(vx);
        } else if (fabs(vy) > 0.05) {
            dir = (vy > 0) ? "up" : "down";
            mag = fabs(vy);
        }
        int speed = (int)(mag * 8.0) + 2;
        if (speed < 1) speed = 1;
        if (speed > 10) speed = 10;
        int steps = is_cont ? 800 : (int)(mag * 400.0 + 100.0);
        hw_ptz_move(dir, steps, speed, is_cont);
        cfw_log("[ONVIF] %s dir=%s speed=%d", is_cont ? "ContinuousMove" : "RelativeMove", dir, speed);

        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
            "<s:Body><tptz:%sResponse/></s:Body></s:Envelope>",
            is_cont ? "ContinuousMove" : "RelativeMove");
    } else if (strstr(body, ":Stop") || strstr(body, "<Stop")) {
        hw_ptz_stop();
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
            "<s:Body><tptz:StopResponse/></s:Body></s:Envelope>");
    } else if (strstr(body, "GetNodes") || strstr(body, "GetNode")) {
        int single = (strstr(body, "GetNodes") == NULL);
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tptz:%s><tptz:PTZNode token=\"PTZNode_0\" FixedHomePosition=\"false\">"
            "<tt:Name>TMI8150B_SPI</tt:Name>"
            "<tt:SupportedPTZSpaces>"
            "<tt:ContinuousPanTiltVelocitySpace><tt:URI>http://www.onvif.org/ver10/tptz/PanTiltSpaces/VelocityGenericSpace</tt:URI>"
            "<tt:XRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:XRange><tt:YRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:YRange></tt:ContinuousPanTiltVelocitySpace>"
            "<tt:RelativePanTiltTranslationSpace><tt:URI>http://www.onvif.org/ver10/tptz/PanTiltSpaces/TranslationGenericSpace</tt:URI>"
            "<tt:XRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:XRange><tt:YRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:YRange></tt:RelativePanTiltTranslationSpace>"
            "</tt:SupportedPTZSpaces><tt:MaximumNumberOfPresets>12</tt:MaximumNumberOfPresets><tt:HomeSupported>true</tt:HomeSupported>"
            "</tptz:PTZNode></tptz:%s></s:Body></s:Envelope>",
            single ? "GetNodeResponse" : "GetNodesResponse",
            single ? "GetNodeResponse" : "GetNodesResponse");
    } else if (strstr(body, "GetConfigurationOptions")) {
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tptz:GetConfigurationOptionsResponse><tptz:PTZConfigurationOptions>"
            "<tt:Spaces>"
            "<tt:ContinuousPanTiltVelocitySpace><tt:URI>http://www.onvif.org/ver10/tptz/PanTiltSpaces/VelocityGenericSpace</tt:URI>"
            "<tt:XRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:XRange><tt:YRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:YRange></tt:ContinuousPanTiltVelocitySpace>"
            "<tt:RelativePanTiltTranslationSpace><tt:URI>http://www.onvif.org/ver10/tptz/PanTiltSpaces/TranslationGenericSpace</tt:URI>"
            "<tt:XRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:XRange><tt:YRange><tt:Min>-1.0</tt:Min><tt:Max>1.0</tt:Max></tt:YRange></tt:RelativePanTiltTranslationSpace>"
            "</tt:Spaces>"
            "<tt:PTZTimeout><tt:Min>PT1S</tt:Min><tt:Max>PT10S</tt:Max></tt:PTZTimeout>"
            "</tptz:PTZConfigurationOptions></tptz:GetConfigurationOptionsResponse></s:Body></s:Envelope>");
    } else if (strstr(body, "GetConfigurations") || strstr(body, "GetConfiguration")) {
        int single = (strstr(body, "GetConfigurations") == NULL);
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tptz:%s><tptz:PTZConfiguration token=\"PTZCfg_0\">"
            "<tt:Name>PTZ_SPI</tt:Name><tt:UseCount>1</tt:UseCount><tt:NodeToken>PTZNode_0</tt:NodeToken>"
            "<tt:DefaultPTZSpeed><tt:PanTilt x=\"0.5\" y=\"0.5\"/></tt:DefaultPTZSpeed>"
            "<tt:DefaultPTZTimeout>PT4S</tt:DefaultPTZTimeout>"
            "</tptz:PTZConfiguration></tptz:%s></s:Body></s:Envelope>",
            single ? "GetConfigurationResponse" : "GetConfigurationsResponse",
            single ? "GetConfigurationResponse" : "GetConfigurationsResponse");
    } else if (strstr(body, "GetPresets")) {
        ptz_preset_t ps[MAX_PTZ_PRESETS];
        hw_ptz_get_presets(ps, MAX_PTZ_PRESETS);
        char plist[4096] = {0};
        size_t pos = 0;
        for (int i = 0; i < MAX_PTZ_PRESETS; i++) {
            if (!ps[i].used) continue;
            double nx = (double)ps[i].pan / 2000.0;
            double ny = (double)ps[i].tilt / 600.0;
            if (nx > 1.0) nx = 1.0; if (nx < -1.0) nx = -1.0;
            if (ny > 1.0) ny = 1.0; if (ny < -1.0) ny = -1.0;
            pos += (size_t)snprintf(plist + pos, sizeof(plist) - pos,
                "<tptz:Preset token=\"Preset_%d\"><tt:Name>%s</tt:Name>"
                "<tt:PTZPosition><tt:PanTilt x=\"%.3f\" y=\"%.3f\"/></tt:PTZPosition></tptz:Preset>",
                i + 1, ps[i].name, nx, ny);
        }
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tptz:GetPresetsResponse>%s</tptz:GetPresetsResponse></s:Body></s:Envelope>", plist);
    } else if (strstr(body, "RemovePreset")) {
        char tok[32] = "";
        extract_xml_tag(body, "PresetToken", tok, sizeof(tok));
        int slot = 0;
        if (sscanf(tok, "Preset_%d", &slot) == 1 || (slot = atoi(tok)) > 0) {
            hw_ptz_preset_delete(slot - 1);
        }
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
            "<s:Body><tptz:RemovePresetResponse/></s:Body></s:Envelope>");
    } else if (strstr(body, "GotoPreset")) {
        char tok[32] = "";
        extract_xml_tag(body, "PresetToken", tok, sizeof(tok));
        int slot = 0;
        if (sscanf(tok, "Preset_%d", &slot) == 1 || (slot = atoi(tok)) > 0) {
            hw_ptz_preset_goto(slot - 1);
        }
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
            "<s:Body><tptz:GotoPresetResponse/></s:Body></s:Envelope>");
    } else if (strstr(body, "SetPreset")) {
        char name[32] = "ONVIF";
        extract_xml_tag(body, "PresetName", name, sizeof(name));
        ptz_preset_t ps[MAX_PTZ_PRESETS];
        hw_ptz_get_presets(ps, MAX_PTZ_PRESETS);
        int slot = 0;
        for (int i = 0; i < MAX_PTZ_PRESETS; i++) { if (!ps[i].used) { slot = i; break; } }
        hw_ptz_preset_save(slot, name);
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
            "<s:Body><tptz:SetPresetResponse><tptz:PresetToken>Preset_%d</tptz:PresetToken></tptz:SetPresetResponse></s:Body></s:Envelope>",
            slot + 1);
    } else if (strstr(body, "GotoHomePosition")) {
        hw_ptz_goto_home();
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
            "<s:Body><tptz:GotoHomePositionResponse/></s:Body></s:Envelope>");
    } else if (strstr(body, "GetStatus")) {
        int pan = 0, tilt = 0, moving = 0, cal = 0;
        hw_ptz_get_position(&pan, &tilt, &moving, &cal);
        double nx = (double)pan / 2000.0;
        double ny = (double)tilt / 600.0;
        if (nx > 1.0) nx = 1.0; if (nx < -1.0) nx = -1.0;
        if (ny > 1.0) ny = 1.0; if (ny < -1.0) ny = -1.0;
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
            "<s:Body><tptz:GetStatusResponse><tptz:PTZStatus>"
            "<tt:Position><tt:PanTilt x=\"%.3f\" y=\"%.3f\"/></tt:Position>"
            "<tt:MoveStatus><tt:PanTilt>%s</tt:PanTilt></tt:MoveStatus>"
            "</tptz:PTZStatus></tptz:GetStatusResponse></s:Body></s:Envelope>",
            nx, ny, moving ? "MOVING" : "IDLE");
    } else {
        /* Log unhandled ONVIF probe so any future HA call is immediately visible in /api/logs */
        const char *btag = strstr(body, "Body>");
        cfw_log("[ONVIF] Unhandled %s: %.120s", path, btag ? btag + 5 : body);
        snprintf(resp, 12288,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\"><s:Body/></s:Envelope>");
    }

    send_soap(sock, resp);
    free(resp);
    return 0;
}

/* ---- WS-Discovery (UDP 239.255.255.250:3702) ---- */
static void *ws_discovery_thread(void *arg) {
    (void)arg;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return NULL;

    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(3702);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(s);
        return NULL;
    }

    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr("239.255.255.250");
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

    cfw_log("[ONVIF] WS-Discovery active on 239.255.255.250:3702 (Profile S + PTZ)");

    char buf[2048];
    while (g_running) {
        struct pollfd pfd = { .fd = s, .events = POLLIN };
        if (poll(&pfd, 1, 1000) <= 0) continue;

        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(s, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &slen);
        if (n <= 0) continue;
        buf[n] = '\0';

        pthread_mutex_lock(&g_cfg_lock);
        int en = g_cfg.onvif_enabled;
        int hport = g_cfg.http_port;
        pthread_mutex_unlock(&g_cfg_lock);
        if (!en) continue;

        if (!strstr(buf, "Probe") || strstr(buf, "ProbeMatches")) continue;

        char msg_id[128] = "uuid:00000000-0000-0000-0000-000000000000";
        extract_xml_tag(buf, "MessageID", msg_id, sizeof(msg_id));

        hw_status_t st;
        hw_read_status(&st);
        const char *ip = st.ip_addr[0] ? st.ip_addr : "192.168.3.23";

        char reply[1600];
        int rlen = snprintf(reply, sizeof(reply),
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
            "xmlns:a=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
            "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
            "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
            "<s:Header>"
            "<a:MessageID>uuid:ipc365-cfw-%u</a:MessageID>"
            "<a:RelatesTo>%s</a:RelatesTo>"
            "<a:To>http://schemas.xmlsoap.org/ws/2004/08/addressing/role/anonymous</a:To>"
            "<a:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/ProbeMatches</a:Action>"
            "</s:Header>"
            "<s:Body><d:ProbeMatches><d:ProbeMatch>"
            "<a:EndpointReference><a:Address>urn:uuid:ipc365-v851se-%s</a:Address></a:EndpointReference>"
            "<d:Types>dn:NetworkVideoTransmitter</d:Types>"
            "<d:Scopes>onvif://www.onvif.org/type/video_encoder onvif://www.onvif.org/type/ptz onvif://www.onvif.org/Profile/Streaming onvif://www.onvif.org/name/IPC365-3Lens</d:Scopes>"
            "<d:XAddrs>http://%s:%d/onvif/device_service</d:XAddrs>"
            "<d:MetadataVersion>1</d:MetadataVersion>"
            "</d:ProbeMatch></d:ProbeMatches></s:Body></s:Envelope>",
            (unsigned int)time(NULL), msg_id,
            st.mac_addr[0] ? st.mac_addr : "001122334455", ip, hport);

        sendto(s, reply, (size_t)rlen, MSG_NOSIGNAL, (struct sockaddr *)&src, slen);
    }
    close(s);
    return NULL;
}

int onvif_discovery_start(void) {
    return pthread_create(&g_wsd_thread, NULL, ws_discovery_thread, NULL);
}
