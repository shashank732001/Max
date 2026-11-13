// maxgate: the frozensets of the shell vocabulary (riskgate.py "shell vocabulary (B5)"), transcribed word for word.
#include "gate/internal.hpp"

namespace max::gate::vocab {

namespace {
StrSet S(const char* words) {
  auto v = py::split_ws(words);
  return StrSet(v.begin(), v.end());
}
StrSet U(StrSet a, const StrSet& b) {
  a.insert(b.begin(), b.end());
  return a;
}
}  // namespace

const StrSet kDelete = S("rm del erase ri rd rmdir remove-item unlink shred srm rimraf clear-recyclebin");
const StrSet kWrite = S(
    "set-content sc add-content ac out-file tee tee-object new-item ni copy-item copy cp cpi xcopy robocopy "
    "move-item move mv mi rename-item ren rename rni set-item si clear-content clc clear-item cli "
    "expand-archive compress-archive tar 7z unzip touch mklink attrib compact");
const StrSet kMkdir = {"mkdir", "md"};
const StrSet kKill = S("stop-process spps kill taskkill pkill killall");
const StrSet kReg = S("reg regedit regini new-itemproperty set-itemproperty sp remove-itemproperty rp rename-itemproperty");
const StrSet kDl = S(
    "invoke-webrequest iwr curl wget invoke-restmethod irm start-bitstransfer bitsadmin scp sftp ftp rsync "
    "downloadstring downloadfile uploadfile httpclient webclient");
const StrSet kExecdyn = S("iex invoke-expression eval invoke-command icm");
const StrSet kInterp = S("python python3 py pythonw node deno bun ruby perl php java cscript wscript bash sh zsh powershell pwsh cmd wsl");
const StrSet kLolbin = S("mshta regsvr32 rundll32 installutil msbuild cmstp regasm regsvcs msiexec");
const StrSet kStart = S("start start-process saps invoke-item ii explorer");
const StrSet kTaskcmd = S("schtasks at register-scheduledtask unregister-scheduledtask set-scheduledtask disable-scheduledtask");
const StrSet kSvcCmds = S("stop-service spsv start-service sasv restart-service suspend-service new-service set-service remove-service net");
const StrSet kPowerCmds = S("shutdown stop-computer restart-computer logoff");
const StrSet kCd = S("cd set-location sl chdir pushd push-location popd pop-location");
const StrSet kShellCFlags = S("-c -lc -ic -command /c /k");
const StrSet kData = S("echo write-output write write-host printf select-string sls findstr grep egrep fgrep rg out-host");
const StrSet kDataReaders = S("select-string sls findstr grep egrep fgrep rg");
const StrSet kUnixCmds = S("rm unlink shred srm rimraf cp mv ls cat head tail touch find tar unzip ln");
const StrSet kSlashCmds = S(
    "robocopy xcopy attrib compact schtasks reg net sc shutdown taskkill tasklist format chkdsk icacls "
    "cmdkey netsh wmic bcdedit ipconfig vssadmin wevtutil mountvol dir del erase rd md mkdir copy "
    "move ren cmd start ping rmdir mkdir");
const StrSet kAllowlist = S(
    "dir ls gci get-childitem cat type gc get-content head tail less more wc sort uniq tree pwd get-location cd set-location "
    "sl chdir pushd popd echo write-output write-host printf get-date whoami hostname ipconfig systeminfo tasklist "
    "get-process gps ps get-service gsv where get-command gcm select-string sls findstr grep egrep fgrep rg find "
    "measure-object sort-object select-object where-object foreach-object format-table format-list format-wide out-string "
    "test-path test-connection ping resolve-dnsname nslookup get-netadapter get-netipaddress netstat get-computerinfo "
    "get-volume get-psdrive get-item gi get-itemproperty gp get-ciminstance get-wmiobject get-winevent get-hotfix get-acl "
    "get-filehash compare-object convertto-json convertfrom-json get-help get-member get-clipboard set-clipboard "
    "start-sleep get-scheduledtask get-localuser get-mpcomputerstatus start-mpscan get-netfirewallrule nvidia-smi "
    "notepad calc mspaint taskmgr control snippingtool "
    "select ft fl fw format-custom measure group group-object get-unique gu % ? foreach out-null convertto-csv "
    "convertfrom-csv");
const StrSet kForeachCmds = {"%", "foreach", "foreach-object"};
const StrSet kEnumCmds = S("get-childitem gci ls dir tree find get-item gi");
const StrSet kReaders = U(U(S("get-content gc cat type more less head tail select-string sls findstr grep egrep fgrep rg copy-item cp cpi copy "
                              "move-item mv mi move robocopy xcopy compress-archive tar 7z zip unzip xargs certutil format-hex fhx import-csv "
                              "import-clixml invoke-webrequest iwr curl wget invoke-restmethod irm scp rsync base64 od xxd strings hexdump "
                              "md5sum sha256sum cmp diff fc comp openssl get-filehash"),
                            kInterp),
                          kExecdyn);
const StrSet kListing = S("get-childitem gci ls dir tree");
const StrSet kArchivers = S("compress-archive tar 7z zip");
const StrSet kFileReaders = S(
    "get-content gc cat type more less head tail select-string sls findstr grep egrep fgrep rg format-hex fhx import-csv "
    "import-clixml get-filehash copy-item cp cpi copy move-item mv mi move robocopy xcopy compress-archive tar 7z certutil");
const StrSet kFileCmds = U(U(U(U(kFileReaders, kDelete), kWrite), kMkdir), S("get-childitem gci ls dir tree get-item gi"));
const StrSet kCopyEnum = S("copy-item cp cpi copy move-item mv mi compress-archive tar 7z zip robocopy xcopy");
const StrSet kAlwaysRecursive = S("find tree compress-archive tar 7z zip");
const StrSet kPipeMeta = S(
    "select-object select where-object where ? sort-object sort measure-object measure format-table ft "
    "format-list fl format-wide fw format-custom out-string out-host out-null group-object group "
    "get-unique gu");
const StrSet kKnownExtra = S("git gh winget pip pip3 python python3 py");
const StrSet kFamilyWords = S(
    "setx robocopy format diskpart fdisk dd mkfs icacls takeown fsutil bcdedit secedit manage-bde "
    "mimikatz runas sudo gsudo psexec psexec64 enable-psremoting ngrok cloudflared "
    "new-smbshare send-mailmessage blat mailsend msg optimize-volume choco dism install-module "
    "install-package uninstall-package add-appxpackage invoke-wmimethod invoke-cimmethod "
    "register-wmievent clear-eventlog set-executionpolicy add-type");
const StrSet kPsValueFlags = {"-include", "-exclude", "-filter", "-name", "-value", "-type", "-itemtype"};
const StrSet kStartValueFlags = U(kPsValueFlags, {"-verb", "-argumentlist", "-workingdirectory", "-windowstyle"});
const StrSet kScSubs = S(
    "query queryex start stop pause continue create config delete failure sdset privs qc qfailure "
    "sdshow getdisplayname getkeyname enumdepend control interrogate");
const StrSet kSensitiveProcs = S("csrss lsass smss wininit winlogon services svchost system dwm msmpeng securityhealthservice");
const StrSet kKnown = [] {
  StrSet k;
  for (const StrSet* s : {&kAllowlist, &kKnownExtra, &kFamilyWords, &kDelete, &kWrite, &kMkdir, &kKill, &kReg, &kDl, &kExecdyn, &kInterp,
                          &kLolbin, &kStart, &kTaskcmd, &kSvcCmds, &kPowerCmds})
    k.insert(s->begin(), s->end());
  return k;
}();

}  // namespace max::gate::vocab

namespace max::gate {
// Ruling e: -Recurse and its prefixes, --recursive, unix short clusters (-rf, -fr, -rfv) and cmd's /s.
const char* const RECURSE_RX = R"(-r(?:e(?:c(?:u(?:r(?:s(?:e)?)?)?)?)?)?(?::\S*)?|--recursive|-(?=[a-z]{2,4}$)[fivd]*r[rfivd]*|/s)";
const char* const DEPTH_RX = R"(-de(?:p(?:t(?:h)?)?)?(?::\S*)?)";
const char* const FORCE_RX = R"(-fo(?:r(?:c(?:e)?)?)?(?::\S*)?|--force|-f)";
const char* const MEMBERNAME_RX = R"(-m(?:e(?:m(?:b(?:e(?:r(?:n(?:a(?:m(?:e)?)?)?)?)?)?)?)?)?(?::.*)?)";
}  // namespace max::gate
