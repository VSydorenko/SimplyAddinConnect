#include "../../core/pch.h"
#include "UapkiHidingRules.h"
#include <algorithm>

using Hiding::Condition;
using Hiding::Place;
using Hiding::Rule;

namespace UapkiHiding {
namespace {

// Методи й поля - extern/uapki/doc/UAPKI-PM-2.0.16.md; result.cmProviders в INIT - docs/architecture/uapki.md.
// Поле, якого тут немає, приховане.
const std::vector<std::string>& Methods() {
    static const std::vector<std::string> methods = {
        "VERSION", "INIT", "DEINIT", "PROVIDERS", "STORAGES", "STORAGE_INFO", "OPEN", "CLOSE", "KEYS", "SELECT_KEY",
        "CREATE_KEY", "DELETE_KEY", "GET_CSR", "BUILD_CSR_2PASS", "VERIFY_CSR", "CHANGE_PASSWORD", "INIT_KEY_USAGE",
        "SIGN", "BUILD_CMS_2PASS", "MODIFY_CMS", "VERIFY", "ENCRYPT", "DECRYPT", "ADD_CERT", "CERT_INFO", "GET_CERT",
        "LIST_CERTS", "REMOVE_CERT", "VERIFY_CERT", "GENERATE_CERTBUNDLE", "CERT_STATUS_BY_OCSP", "ADD_CRL", "CRL_INFO",
        "LIST_CRLS", "REMOVE_CRL", "RANDOM_BYTES", "DIGEST", "ASN1_DECODE", "ASN1_ENCODE" };
    return methods;
}

using Paths = std::initializer_list<const char*>;

class Builder {
public:
    Hiding::Table table{ { { "CallUapki", "Method", Methods() } }, {} };

    void Args(const char* method, const Rule& rule, Paths paths, const Condition& when = {}) {
        for (const char* path : paths) Add(method, Place::Args, std::string("Params.") + path, rule, when);
    }
    void Result(const char* method, const Rule& rule, Paths paths, const std::string& prefix = "result.") {
        for (const char* path : paths) Add(method, Place::Result, prefix + path, rule);
    }
    void Add(const char* method, Place place, const std::string& path, const Rule& rule, const Condition& when = {}) {
        table.entries.push_back({ std::string("CallUapki/") + method, place, path, rule, when });
    }
};

Hiding::Table Build() {
    // ---- Дозволене: завжди за виглядом ----
    // Вузол OID - до 6 цифр: ні код особи, ні ЄДРПОУ, ні номер картки в нього не вміщаються.
    const std::string oidText = "[0-2](\\.(0|[1-9][0-9]{0,5})){2,20}";
    const Rule oid = Rule::Pattern(oidText);
    const Rule time = Rule::Pattern("(19|20)[0-9]{2}-(0[1-9]|1[0-2])-(0[1-9]|[12][0-9]|3[01]) ([01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9]");
    // Від 20 знаків: номер картки в шаблон не вміщається. Лише в результаті бібліотеки, у параметрах номер ховається.
    const Rule certNumber = Rule::Pattern("([0-9A-Fa-f]{2}){10,32}");
    const Rule providerFile = Rule::Pattern("cm-[a-z]{2,20}[0-9]{0,2}[a-z]?(_x86|_x64)?");
    const Rule providerId = Rule::Words({ "PKCS12", "PKCS11", "TOKEN" });
    const Rule signatureFormat = Rule::Words({
        "RAW", "CMS", "CAdES-BES", "CAdES-T", "CAdES-C", "CAdES-XL", "CAdES-LT", "CAdES-A", "CAdES-LTA" });
    const Rule status = Rule::Words({
        "UNDEFINED", "NOT PRESENT", "INDETERMINATE", "FAILED", "INVALID", "VALID", "VALID WITHOUT KEYUSAGE",
        "TOTAL-FAILED", "TOTAL-VALID", "NONE", "EXPIRED", "GOOD", "REVOKED", "UNKNOWN",
        "SUCCESSFUL", "MALFORMED_REQUEST", "INTERNAL_ERROR", "TRY_LATER", "SIG_REQUIRED", "UNAUTHORIZED",
        "UNSPECIFIED", "KEY_COMPROMISE", "CA_COMPROMISE", "AFFILIATION_CHANGED", "SUPERSEDED", "CESSATION_OF_OPERATION",
        "CERTIFICATE_HOLD", "REMOVE_FROM_CRL", "PRIVILEGE_WITHDRAWN", "AA_COMPROMISE" });
    const Rule flag = Rule::Flag();
    const Rule count = Rule::Integer();
    const Rule path = Rule::Path();
    // ---- Приховане: у параметрах правило лишає назву поля, у відповіді - довжину розкодованого ----
    const Rule secret = Rule::Secret();         // паролі, ключі, імена й адреси: довжина теж щось видає
    const Rule data = Rule::Data();
    const Rule base64 = Rule::Base64();
    const Rule document = Rule::Document();     // підписувані дані, документ, підпис

    Builder rules;
    rules.Add("*", Place::Args, "Params", Rule::JsonOrPairs());
    rules.Add("*", Place::Result, "", Rule::JsonText());

    // Сталі фрази складає обгортка (UAPKIConnectHelper, AddinUAPKIConnect); решта error - код бібліотеки.
    const Rule error = Rule::ErrorCode({
        "Invalid JSON parameters", "Invalid parameters format", "Failed to inject provider configuration",
        "No response from UAPKI library", "Unknown error", "Unknown exception" });
    const auto answer = [&](const char* method, const std::string& prefix) {
        rules.Result(method, count, { "errorCode" }, prefix);
        rules.Result(method, Rule::Words(Methods()), { "method" }, prefix);
        rules.Result(method, error, { "error" }, prefix);
    };
    answer("*", "");

    // ---- INIT ----
    rules.Args("INIT", path, { "configFile", "cmProviders.dir", "certCache.path", "crlCache.path" });
    rules.Args("INIT", providerFile, { "cmProviders.allowedProviders.lib" });
    rules.Args("INIT", data, { "cmProviders.allowedProviders.config" });
    rules.Args("INIT", base64, { "certCache.trustedCerts" });
    rules.Args("INIT", flag, { "offline", "skipSelfTest", "validationByCrl", "crlCache.useDeltaCrl", "tsp.certReq", "tsp.forced" });
    rules.Args("INIT", count, { "ocsp.nonceLen", "tsp.nonceLen" });
    rules.Args("INIT", oid, { "tsp.policyId" });
    rules.Args("INIT", secret, { "tsp.url", "proxy.url", "proxy.credentials" });
    // Без жодного провайдера обгортка вкладає відповідь бібліотеки в uapkiResponse.
    answer("INIT", "uapkiResponse.");
    for (const char* prefix : { "result.", "uapkiResponse.result." }) {
        rules.Result("INIT", count, { "countCmProviders", "certCache.countCerts", "certCache.countTrustedCerts", "crlCache.countCrls",
                                      "ocsp.nonceLen", "tsp.nonceLen", "cmProviders.requested", "cmProviders.loaded",
                                      "cmProviders.failed.errorCode" }, prefix);
        rules.Result("INIT", providerFile, { "cmProviders.failed.lib" }, prefix);
        rules.Result("INIT", error, { "cmProviders.failed.error" }, prefix);
        rules.Result("INIT", flag, { "alreadyInitialized", "offline", "validationByCrl", "crlCache.useDeltaCrl", "tsp.certReq",
                                     "tsp.forced" }, prefix);
        rules.Result("INIT", oid, { "tsp.policyId" }, prefix);
        rules.Result("INIT", secret, { "tsp.url", "proxy.url" }, prefix);
    }
    // Назви полів, що різняться, дає 1С, тож видно лише відомі.
    rules.Result("INIT", Rule::Words({ "configFile", "cmProviders", "certCache", "crlCache", "offline", "ocsp", "proxy", "tsp",
                                       "validationByCrl" }), { "configMismatch" });

    // ---- Сховище й ключі ----
    rules.Args("OPEN", providerId, { "provider" });
    rules.Args("OPEN", Rule::Words({ "RW", "RO", "CREATE" }), { "mode" });
    rules.Args("OPEN", Rule::Path({ "file://memory" }), { "storage" });
    rules.Args("OPEN", secret, { "password", "username" });
    rules.Args("OPEN", base64, { "openParams.bytes" });
    rules.Args("OPEN", oid, { "openParams.createPfx.bagCipher", "openParams.createPfx.bagKdf", "openParams.createPfx.macAlgo" });
    rules.Args("OPEN", count, { "openParams.createPfx.iterations" });
    rules.Result("OPEN", Rule::Path({ "file://memory" }), { "id" });      // повторює storage
    rules.Result("OPEN", oid, { "mechanisms.id", "mechanisms.signAlgo", "mechanisms.keyAlgo", "mechanisms.dhKdf" });
    rules.Args("CHANGE_PASSWORD", secret, { "newPassword" });

    rules.Args("STORAGES", data, { "provider" });
    rules.Args("STORAGE_INFO", data, { "provider", "storage" });
    rules.Args("KEYS", data, { "returnPublicKey" });
    rules.Args("SELECT_KEY", data, { "id" });
    rules.Args("SELECT_KEY", base64, { "certId" });
    rules.Args("CREATE_KEY", data, { "mechanismId", "parameterId" });
    rules.Args("CREATE_KEY", secret, { "label", "application" });
    rules.Args("DELETE_KEY", data, { "id" });
    rules.Result("OPEN", secret, { "label" });
    rules.Result("STORAGES", secret, { "storages.label" });
    rules.Result("STORAGE_INFO", secret, { "label" });
    rules.Result("KEYS", secret, { "keys.label", "keys.application" });
    rules.Result("KEYS", base64, { "keys.publicKey" });
    rules.Result("SELECT_KEY", secret, { "label", "application" });
    rules.Result("SELECT_KEY", base64, { "certId", "certificate" });

    // ---- Підпис ----
    rules.Args("SIGN", signatureFormat, { "signParams.signatureFormat" });
    rules.Args("SIGN", oid, { "signParams.signAlgo", "signParams.digestAlgo" });
    rules.Args("SIGN", flag, { "signParams.detachedData", "signParams.includeCert", "signParams.includeTime",
                               "signParams.includeContentTS", "dataTbs.isDigest", "options.ignoreCertStatus" });
    rules.Args("SIGN", data, { "signParams.signaturePolicy", "dataTbs.id", "dataTbs.type", "dataTbs.ptr",
                               "dataTbs.signedAttributes", "dataTbs.unsignedAttributes" });
    rules.Args("SIGN", base64, { "dataTbs.bytes" }, Condition::Is("isDigest", { "true" }));
    rules.Args("SIGN", document, { "dataTbs.bytes" });
    rules.Args("SIGN", path, { "dataTbs.file" });
    rules.Args("SIGN", count, { "dataTbs.size" });
    rules.Result("SIGN", oid, { "digestAlgo" });
    rules.Result("SIGN", document, { "signatures.bytes" });
    rules.Result("SIGN", base64, { "signerCertId", "signatures.messageDigest" });
    rules.Result("SIGN", time, { "signatures.signingTime", "signatures.contentTimeStamp", "signatures.signatureTimeStamp",
                                 "signatures.archiveTimeStamp" });

    rules.Args("BUILD_CMS_2PASS", signatureFormat, { "step2.signatureFormat" });
    rules.Args("BUILD_CMS_2PASS", oid, { "step1.digestAlgo", "step2.signAlgo", "step2.digestAlgo" });
    rules.Args("BUILD_CMS_2PASS", flag, { "step1.includeTime", "step1.includeSigningCert", "step1.includeContentTS",
                                          "step2.includeCert", "step2.options.ignoreCertStatus" });
    rules.Args("BUILD_CMS_2PASS", time, { "step1.signingTime" });
    rules.Args("BUILD_CMS_2PASS", document, { "step2.signBytes", "step2.contentBytes" });
    rules.Args("BUILD_CMS_2PASS", base64, { "step1.digestAlgoParams", "step1.messageDigest", "step1.certId", "step2.bytes",
                                            "step2.signAlgoParams", "step2.digestAlgoParams", "step2.certId", "step2.keyId" });
    rules.Args("BUILD_CMS_2PASS", data, { "step1.contentType", "step1.signedAttributes", "step2.unsignedAttributes" });
    rules.Result("BUILD_CMS_2PASS", time, { "step1.signingTime" });
    rules.Result("BUILD_CMS_2PASS", document, { "step2.bytes" });
    rules.Result("BUILD_CMS_2PASS", base64, { "step1.bytes", "step1.digestBytes" });

    rules.Args("MODIFY_CMS", document, { "bytes", "add.bytes", "add.content" });
    rules.Args("MODIFY_CMS", base64, { "add.certificates", "add.crls" });
    rules.Args("MODIFY_CMS", flag, { "add.isSignerInfo", "options.returnContent", "options.returnCerts", "options.returnCrls",
                                     "options.returnEncodedSignerInfo", "remove.content", "remove.certificates", "remove.crls" });
    rules.Args("MODIFY_CMS", data, { "add.signIndex", "remove.signIndex" });
    rules.Result("MODIFY_CMS", oid, { "digestAlgorithms", "signatureInfos.signAlgo", "signatureInfos.digestAlgo" });
    rules.Result("MODIFY_CMS", document, { "bytes", "content.bytes", "signatureInfos.bytes" });
    rules.Result("MODIFY_CMS", base64, { "certificates", "crls", "signatureInfos.issuerBytes", "signatureInfos.messageDigest" });

    rules.Args("VERIFY", base64, { "signature.content" }, Condition::Is("isDigest", { "true" }));
    rules.Args("VERIFY", document, { "signature.bytes", "signature.content" });
    rules.Args("VERIFY", path, { "signature.file" });
    rules.Args("VERIFY", count, { "signature.size" });
    rules.Args("VERIFY", flag, { "signature.isDigest", "options.onlyCrl" });
    rules.Args("VERIFY", oid, { "signParams.signAlgo" });
    rules.Args("VERIFY", base64, { "signerPubkey.certificate", "signerPubkey.certId", "signerPubkey.spki" });
    rules.Args("VERIFY", Rule::Words({ "STRUCT", "CHAIN", "FULL" }), { "options.validationType" });
    rules.Args("VERIFY", data, { "signature.ptr", "options.verifySignerInfoIndex" });
    rules.Result("VERIFY", status, { "statusSignature" });                 // формат RAW
    rules.Result("VERIFY", document, { "content.bytes" });
    rules.Result("VERIFY", base64, { "certIds" });
    const std::string signer = "result.signatureInfos.";
    rules.Result("VERIFY", signatureFormat, { "signatureFormat" }, signer);
    rules.Result("VERIFY", flag, { "validSignatures", "validDigests" }, signer);
    rules.Result("VERIFY", status, { "status", "statusSignature", "statusMessageDigest", "statusEssCert", "statusCertificateRefs",
                                     "certificateRefs.status" }, signer);
    rules.Result("VERIFY", oid, { "signAlgo", "digestAlgo" }, signer);
    rules.Result("VERIFY", time, { "bestSignatureTime", "signingTime" }, signer);
    rules.Result("VERIFY", base64, { "signerCertId", "certValues" }, signer);
    rules.Result("VERIFY", secret, { "expectedCrls.url" }, signer);
    for (const char* stamp : { "contentTS.", "signatureTS.", "archiveTS." }) {
        rules.Result("VERIFY", time, { "genTime" }, signer + stamp);
        rules.Result("VERIFY", oid, { "hashAlgo" }, signer + stamp);
        rules.Result("VERIFY", status, { "statusDigest", "statusSignature" }, signer + stamp);
        rules.Result("VERIFY", base64, { "hashedMessage", "signerCertId" }, signer + stamp);
    }
    const std::string chain = signer + "certificateChain.";
    rules.Result("VERIFY", flag, { "expired", "selfSigned", "trusted" }, chain);
    rules.Result("VERIFY", status, { "statusSignature", "statusValidation", "validateByCRL.status", "validateByCRL.statusSignature",
                                     "validateByCRL.revocationReason", "validateByOCSP.status", "validateByOCSP.statusSignature",
                                     "validateByOCSP.responseStatus", "validateByOCSP.revocationReason" }, chain);
    rules.Result("VERIFY", secret, { "CN", "validateByCRL.CN" }, chain);
    rules.Result("VERIFY", base64, { "subjectCertId", "issuerCertId", "validateByCRL.crlId", "validateByCRL.issuerCertId",
                                     "validateByOCSP.signerCertId" }, chain);

    // ---- Сертифікати й списки відкликаних ----
    rules.Args("CERT_INFO", base64, { "bytes", "certId" });
    rules.Result("CERT_INFO", certNumber, { "serialNumber" });
    rules.Result("CERT_INFO", time, { "validity.notBefore", "validity.notAfter" });
    rules.Result("CERT_INFO", oid, { "subjectPublicKeyInfo.algorithm", "signatureInfo.algorithm" });
    rules.Result("CERT_INFO", flag, { "selfSigned" });
    rules.Result("CERT_INFO", base64, { "subjectPublicKeyInfo.bytes", "subjectPublicKeyInfo.parameters",
                                        "subjectPublicKeyInfo.publicKey", "signatureInfo.parameters", "signatureInfo.signature" });

    rules.Args("VERIFY_CERT", base64, { "bytes", "certId" });
    rules.Args("VERIFY_CERT", Rule::Words({ "CRL", "OCSP" }), { "validationType" });
    rules.Args("VERIFY_CERT", data, { "validateTime" });
    rules.Result("VERIFY_CERT", time, { "validity.notBefore", "validity.notAfter", "validateByOCSP.thisUpdate", "validateByOCSP.nextUpdate" });
    rules.Result("VERIFY_CERT", flag, { "expired", "selfSigned", "trusted" });
    rules.Result("VERIFY_CERT", status, { "statusSignature", "validateByCRL.status", "validateByCRL.revocationReason",
                                          "validateByCRL.full.statusSignature", "validateByCRL.delta.statusSignature",
                                          "validateByOCSP.status", "validateByOCSP.revocationReason", "validateByOCSP.responseStatus",
                                          "validateByOCSP.statusSignature" });
    rules.Result("VERIFY_CERT", certNumber, { "expectedCerts.serialNumber" });
    rules.Result("VERIFY_CERT", secret, { "validateByCRL.full.url", "validateByCRL.delta.url", "expectedCrls.url" });
    rules.Result("VERIFY_CERT", base64, { "subjectCertId", "issuerCertId", "validateByCRL.full.crlId", "validateByCRL.delta.crlId",
                                          "validateByOCSP.certIds", "validateByOCSP.certId", "expectedCerts.issuerBytes" });

    rules.Args("CRL_INFO", base64, { "bytes", "crlId" });
    rules.Args("CRL_INFO", data, { "showRevokedCerts" });
    rules.Result("CRL_INFO", time, { "thisUpdate", "nextUpdate" });
    rules.Result("CRL_INFO", secret, { "distributionPoints", "freshestCRL" });

    // ---- Шифрування й геш ----
    rules.Args("ENCRYPT", oid, { "content.encryptionAlgo", "recipientInfos.kdfAlgo", "recipientInfos.keyWrapAlgo" });
    rules.Args("ENCRYPT", base64, { "content.bytes", "content.encryptionAlgoParams", "recipientInfos.certId", "originatorCertIds" });
    rules.Args("ENCRYPT", secret, { "content.dataEncryptionKey" });
    rules.Args("ENCRYPT", data, { "content.type", "unprotectedAttrs" });
    rules.Args("DIGEST", oid, { "hashAlgo", "signAlgo" });
    rules.Args("DIGEST", base64, { "bytes" });
    rules.Args("DIGEST", path, { "file" });
    rules.Args("DIGEST", count, { "size" });
    rules.Args("DIGEST", data, { "ptr" });
    rules.Result("DIGEST", oid, { "hashAlgo" });
    rules.Args("DECRYPT", base64, { "bytes" });
    rules.Args("DECRYPT", data, { "options", "noDecrypt" });
    rules.Result("DECRYPT", base64, { "content.bytes", "encryptedContent.bytes", "encryptedContent.parameters", "originatorCertIds",
                                      "originatorCertId", "recipientKeys.issuerBytes", "recipientKeys.certId" });
    rules.Result("DECRYPT", secret, { "encryptedContent.dataEncryptionKey" });
    rules.Args("RANDOM_BYTES", count, { "length" });

    // ---- Решта: лише назви полів і довжини ----
    rules.Args("GET_CSR", data, { "signAlgo", "ignoreProviderGetCsr" });
    rules.Args("GET_CSR", base64, { "signAlgoParams", "subject", "attributes" });
    rules.Args("BUILD_CSR_2PASS", data, { "step1.subjectPublicKeyInfo", "step1.extensionRequest", "step1.digestAlgo", "step2.signAlgo" });
    rules.Args("BUILD_CSR_2PASS", base64, { "step1.subject", "step2.bytes", "step2.signAlgoParams", "step2.signBytes" });
    rules.Result("BUILD_CSR_2PASS", base64, { "step1.bytes", "step1.digestBytes", "step2.bytes" });
    rules.Args("VERIFY_CSR", base64, { "bytes" });
    rules.Args("ADD_CERT", base64, { "bundle", "certificates" });
    rules.Args("ADD_CERT", data, { "permanent", "storage" });
    rules.Result("ADD_CERT", count, { "added.errorCode" });
    rules.Result("ADD_CERT", base64, { "added.certId" });
    rules.Args("GET_CERT", base64, { "certId" });
    rules.Args("LIST_CERTS", data, { "showCertInfos", "storage", "subjectKeyIdentifiers", "subjectKeyId", "offset", "pageSize" });
    rules.Args("LIST_CERTS", base64, { "publicKeyBytes" });
    rules.Result("LIST_CERTS", base64, { "certIds", "certInfos.certId" });
    rules.Args("REMOVE_CERT", base64, { "bytes", "certId" });
    rules.Args("REMOVE_CERT", data, { "permanent", "storage" });
    rules.Args("GENERATE_CERTBUNDLE", base64, { "certificates", "crls" });
    rules.Args("CERT_STATUS_BY_OCSP", secret, { "url" });
    rules.Args("CERT_STATUS_BY_OCSP", data, { "hashAlgo", "serialNumber", "issuerNameHash", "issuerKeyHash", "nonceLen" });
    rules.Args("CERT_STATUS_BY_OCSP", base64, { "issuerCertId", "issuerBytes" });
    rules.Result("CERT_STATUS_BY_OCSP", base64, { "requestBytes", "certIds", "certId" });
    rules.Args("ADD_CRL", base64, { "bytes" });
    rules.Args("ADD_CRL", data, { "permanent" });
    rules.Result("ADD_CRL", base64, { "crlId" });
    rules.Args("LIST_CRLS", data, { "showCrlInfos", "offset", "pageSize" });
    rules.Result("LIST_CRLS", base64, { "crlIds", "crlInfos.crlId" });
    rules.Result("LIST_CRLS", secret, { "crlInfos.distributionPoints", "crlInfos.freshestCRL" });
    rules.Args("REMOVE_CRL", base64, { "crlId" });
    rules.Args("REMOVE_CRL", data, { "permanent" });
    rules.Args("ASN1_DECODE", data, { "items" });
    rules.Args("ASN1_ENCODE", data, { "items" });
    for (const char* method : { "ENCRYPT", "DIGEST", "RANDOM_BYTES", "GET_CSR", "GET_CERT", "GENERATE_CERTBUNDLE", "CERT_STATUS_BY_OCSP" })
        rules.Result(method, base64, { "bytes" });
    return std::move(rules.table);
}

} // namespace

const Hiding::Table& Rules() {
    static const Hiding::Table table = Build();
    return table;
}

bool IsKnownMethod(const std::string& method) {
    return std::find(Methods().begin(), Methods().end(), method) != Methods().end();
}

} // namespace UapkiHiding
