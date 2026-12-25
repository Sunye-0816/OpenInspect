// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "tls_certificate.h"

#include <cstddef>
#include <string>

#include "time_text.h"

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
#include <openssl/asn1.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/pkcs12.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "openssl_handles.h"
#include "utf8_text.h"
#endif

namespace oi {
namespace station {

Json certificateJson(const CertificateInfo& info) {
    Json j;
    j["subject"] = info.subject;
    j["issuer"] = info.issuer;
    j["self_signed"] = info.self_signed;
    j["names"] = Json::array();
    for (const auto& name : info.names) j["names"].push_back(name);
    j["not_before"] = formatLocalTime(info.not_before);
    j["not_after"] = formatLocalTime(info.not_after);
    j["sha256"] = info.sha256;
    j["pem"] = info.pem;
    return j;
}

#if !defined(CPPHTTPLIB_OPENSSL_SUPPORT)

namespace {
Status notSupported() {
    return Status(StatusCode::kUnavailable, "this build has no encryption (OI_WITH_OPENSSL=OFF)");
}
}  // namespace

bool tlsSupported() { return false; }
void initTls() {}
Status describeCertificate(const std::string&, CertificateInfo*) { return notSupported(); }
std::string pemFromDer(const unsigned char*, std::size_t) { return ""; }
std::string derFromPem(const std::string&) { return ""; }
Status generateCertificate(const CertificateRequest&, CertificateAndKey*) { return notSupported(); }
Status importPemCertificate(const std::string&, const std::string&, const std::string&,
                            std::chrono::system_clock::time_point, CertificateAndKey*,
                            std::string*) {
    return notSupported();
}
Status importPkcs12(const std::string&, const std::string&, std::chrono::system_clock::time_point,
                    CertificateAndKey*, std::string*) {
    return notSupported();
}

#else

namespace {

constexpr int kValidDays = 3650;
constexpr std::size_t kMaxCommonName = 64;  // X.520 的上限
constexpr std::size_t kMaxChain = 10;

std::string bioText(BIO* bio) {
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio, &data);
    return size > 0 ? std::string(data, static_cast<std::size_t>(size)) : std::string();
}

std::string keyPem(EVP_PKEY* key) {
    BioPtr bio(BIO_new(BIO_s_mem()));
    if (!bio ||
        PEM_write_bio_PKCS8PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        return "";
    }
    return bioText(bio.get());
}

std::string nameText(const X509_NAME* name) {
    BioPtr bio(BIO_new(BIO_s_mem()));
    // RFC 2253 的转义，但是中文原样输出，顺序同证书里的。
    const unsigned long flags =
        (ASN1_STRFLGS_RFC2253 & ~static_cast<unsigned long>(ASN1_STRFLGS_ESC_MSB)) |
        XN_FLAG_SEP_CPLUS_SPC | XN_FLAG_FN_SN;
    if (!bio || X509_NAME_print_ex(bio.get(), name, 0, flags) < 0) return "";
    return bioText(bio.get());
}

std::string asn1Text(const ASN1_STRING* s) {
    return std::string(reinterpret_cast<const char*>(ASN1_STRING_get0_data(s)),
                       static_cast<std::size_t>(ASN1_STRING_length(s)));
}

std::string ipText(const ASN1_OCTET_STRING* ip) {
    const unsigned char* p = ASN1_STRING_get0_data(ip);
    const int size = ASN1_STRING_length(ip);
    std::string out;
    if (size == 4) {
        for (int i = 0; i < 4; ++i) out += (i ? "." : "") + std::to_string(p[i]);
        return out;
    }
    if (size != 16) return "";
    // IPv6：最长的一串 0 写成 "::"（RFC 5952）。
    int best = -1;
    int best_size = 1;
    for (int i = 0; i < 8; ++i) {
        int n = 0;
        while (i + n < 8 && p[2 * (i + n)] == 0 && p[2 * (i + n) + 1] == 0) ++n;
        if (n > best_size) {
            best = i;
            best_size = n;
        }
    }
    const char* digits = "0123456789abcdef";
    for (int i = 0; i < 8; ++i) {
        if (i == best) {
            out += "::";
            i += best_size - 1;
            continue;
        }
        if (!out.empty() && out.back() != ':') out += ':';
        const int value = p[2 * i] * 256 + p[2 * i + 1];
        bool started = false;
        for (int shift = 12; shift >= 0; shift -= 4) {
            const int digit = (value >> shift) & 15;
            started = started || digit != 0 || shift == 0;
            if (started) out += digits[digit];
        }
    }
    return out;
}

bool toTimePoint(const ASN1_TIME* time, std::chrono::system_clock::time_point* out) {
    std::unique_ptr<ASN1_TIME, OpenSslDeleter> epoch(ASN1_TIME_set(nullptr, 0));
    int days = 0;
    int seconds = 0;
    if (!epoch || ASN1_TIME_diff(&days, &seconds, epoch.get(), time) != 1) return false;
    *out = std::chrono::system_clock::time_point(
        std::chrono::seconds(std::int64_t{86400} * days + seconds));
    return true;
}

bool describe(X509* cert, CertificateInfo* out) {
    CertificateInfo info;
    info.subject = nameText(X509_get_subject_name(cert));
    info.issuer = nameText(X509_get_issuer_name(cert));
    info.self_signed = X509_self_signed(cert, 1) == 1;
    std::unique_ptr<GENERAL_NAMES, OpenSslDeleter> names(static_cast<GENERAL_NAMES*>(
        X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr)));
    for (int i = 0; names && i < sk_GENERAL_NAME_num(names.get()); ++i) {
        const GENERAL_NAME* name = sk_GENERAL_NAME_value(names.get(), i);
        if (name->type == GEN_DNS) info.names.push_back(asn1Text(name->d.dNSName));
        if (name->type == GEN_IPADD) info.names.push_back(ipText(name->d.iPAddress));
        if (name->type == GEN_URI && info.uri.empty())
            info.uri = asn1Text(name->d.uniformResourceIdentifier);
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (!toTimePoint(X509_get0_notBefore(cert), &info.not_before) ||
        !toTimePoint(X509_get0_notAfter(cert), &info.not_after) ||
        X509_digest(cert, EVP_sha256(), digest, &size) != 1) {
        return false;
    }
    const char* digits = "0123456789abcdef";
    for (unsigned int i = 0; i < size; ++i) {
        info.sha256 += digits[digest[i] >> 4];
        info.sha256 += digits[digest[i] & 15];
    }
    info.pem = pemFromX509(cert);
    *out = std::move(info);
    return true;
}

bool addExtension(X509* cert, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, cert, cert, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
    if (ext == nullptr) return false;
    const bool ok = X509_add_ext(cert, ext, -1) == 1;
    X509_EXTENSION_free(ext);
    return ok;
}

// 直接造 GENERAL_NAMES，不拼成 "DNS:a,IP:b" 再让 OpenSSL 解析：名字里有逗号也不会多出一项。
bool addNames(X509* cert, const CertificateRequest& request) {
    std::unique_ptr<GENERAL_NAMES, OpenSslDeleter> names(GENERAL_NAMES_new());
    if (!names) return false;
    const auto push = [&names](int type, ASN1_STRING* value) {
        GENERAL_NAME* name = GENERAL_NAME_new();
        if (name == nullptr || value == nullptr) {
            GENERAL_NAME_free(name);
            ASN1_STRING_free(value);
            return false;
        }
        GENERAL_NAME_set0_value(name, type, value);
        if (sk_GENERAL_NAME_push(names.get(), name) > 0) return true;
        GENERAL_NAME_free(name);
        return false;
    };
    const auto text = [](const std::string& s) -> ASN1_STRING* {
        ASN1_STRING* out = ASN1_IA5STRING_new();
        if (out != nullptr && ASN1_STRING_set(out, s.data(), static_cast<int>(s.size())) != 1) {
            ASN1_STRING_free(out);
            return nullptr;
        }
        return out;
    };
    if (!request.uri.empty() && !push(GEN_URI, text(request.uri))) return false;
    for (const auto& name : request.names) {
        ASN1_OCTET_STRING* ip = a2i_IPADDRESS(name.c_str());
        if (!(ip != nullptr ? push(GEN_IPADD, ip) : push(GEN_DNS, text(name)))) return false;
    }
    ERR_clear_error();  // a2i_IPADDRESS 碰到主机名时会留下错误
    return X509_add1_ext_i2d(cert, NID_subject_alt_name, names.get(), 0, X509V3_ADD_DEFAULT) == 1;
}

// 截到最多 kMaxCommonName 个字符，不切断 UTF-8 字符。
std::string commonName(const std::string& name) {
    std::size_t count = 0;
    std::size_t i = 0;
    for (; i < name.size(); ++i) {
        if ((static_cast<unsigned char>(name[i]) & 0xC0) == 0x80) continue;
        if (++count > kMaxCommonName) break;
    }
    return name.substr(0, i);
}

struct Password {
    const std::string* text;
    bool asked = false;
};

int givePassword(char* buffer, int size, int, void* user) {
    auto* password = static_cast<Password*>(user);
    password->asked = true;
    const std::string& text = *password->text;
    if (text.empty() || text.size() > static_cast<std::size_t>(size)) return -1;
    std::memcpy(buffer, text.data(), text.size());
    return static_cast<int>(text.size());
}

Status refuse(std::string* reason, const char* code, const std::string& message) {
    *reason = code;
    return Status(StatusCode::kInvalidArgument, message);
}

// 能不能给网页服务用，能用时写成 PEM。
Status finishImport(const LoadedCertificate& loaded, std::chrono::system_clock::time_point now,
                    CertificateAndKey* out, std::string* reason) {
    X509* cert = loaded.certificate.get();
    EVP_PKEY* key = loaded.key.get();
    if (X509_check_private_key(cert, key) != 1) {
        ERR_clear_error();
        return refuse(reason, "key_mismatch",
                      "the private key does not belong to the first certificate");
    }
    const int type = EVP_PKEY_get_base_id(key);
    char group[64] = {};
    if (type == EVP_PKEY_EC) EVP_PKEY_get_group_name(key, group, sizeof(group), nullptr);
    const std::string curve = group;
    const bool good_key = (type == EVP_PKEY_RSA && EVP_PKEY_get_bits(key) >= 2048) ||
                          (type == EVP_PKEY_EC &&
                           (curve == "prime256v1" || curve == "secp384r1" || curve == "secp521r1"));
    if (!good_key) {
        return refuse(reason, "bad_certificate",
                      "the key must be RSA with at least 2048 bits, or ECDSA on P-256, P-384 or "
                      "P-521");
    }
    CertificateInfo info;
    if (!describe(cert, &info)) {
        return refuse(reason, "bad_certificate", "cannot read the certificate: " + opensslError());
    }
    if (now > info.not_after || now < info.not_before) {
        return refuse(reason, "certificate_expired",
                      "the certificate is valid from " + formatLocalTime(info.not_before) + " to " +
                          formatLocalTime(info.not_after));
    }
    if (X509_check_purpose(cert, X509_PURPOSE_SSL_SERVER, 0) != 1) {
        return refuse(reason, "bad_certificate", "the certificate is not for web servers");
    }
    // 真的装一次：签名用 SHA-1、中间证书太弱这类问题在这里就看得出来，不等浏览器连的时候。
    std::unique_ptr<SSL_CTX, void (*)(SSL_CTX*)> ctx(SSL_CTX_new(TLS_server_method()),
                                                     SSL_CTX_free);
    bool ok = ctx && SSL_CTX_use_certificate(ctx.get(), cert) == 1 &&
              SSL_CTX_use_PrivateKey(ctx.get(), key) == 1;
    for (const auto& c : loaded.chain) ok = ok && SSL_CTX_add1_chain_cert(ctx.get(), c.get()) == 1;
    if (!ok) {
        return refuse(reason, "bad_certificate", "cannot use the certificate: " + opensslError());
    }
    CertificateAndKey pem;
    pem.certificate = info.pem;
    for (const auto& c : loaded.chain) pem.certificate += pemFromX509(c.get());
    pem.private_key = keyPem(key);
    if (pem.private_key.empty()) {
        return Status(StatusCode::kInternal, "cannot write the private key: " + opensslError());
    }
    *out = std::move(pem);
    return Status::Ok();
}

}  // namespace

BioPtr memoryBio(const std::string& text) {
    if (text.size() > static_cast<std::size_t>(INT_MAX)) return nullptr;
    return BioPtr(BIO_new_mem_buf(text.data(), static_cast<int>(text.size())));
}

std::string opensslError() {
    const unsigned long code = ERR_peek_last_error();
    const char* reason = code != 0 ? ERR_reason_error_string(code) : nullptr;
    ERR_clear_error();
    return reason != nullptr ? reason : "unknown error";
}

std::vector<X509Ptr> readCertificates(const std::string& pem) {
    std::vector<X509Ptr> out;
    BioPtr bio = memoryBio(pem);
    if (!bio) return out;
    while (out.size() < kMaxChain) {
        X509Ptr cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
        if (!cert) {
            // 读到结尾是 PEM_R_NO_START_LINE，别的是写坏了。
            if (ERR_GET_REASON(ERR_peek_last_error()) != PEM_R_NO_START_LINE) out.clear();
            break;
        }
        out.push_back(std::move(cert));
    }
    ERR_clear_error();
    return out;
}

std::string pemFromX509(X509* certificate) {
    BioPtr bio(BIO_new(BIO_s_mem()));
    if (!bio || certificate == nullptr || PEM_write_bio_X509(bio.get(), certificate) != 1) {
        return "";
    }
    return bioText(bio.get());
}

std::string pemFromDer(const unsigned char* data, std::size_t size) {
    X509Ptr cert(d2i_X509(nullptr, &data, static_cast<long>(size)));
    ERR_clear_error();
    return cert ? pemFromX509(cert.get()) : std::string();
}

std::string derFromPem(const std::string& pem) {
    const std::vector<X509Ptr> certs = readCertificates(pem);
    if (certs.empty()) return "";
    unsigned char* data = nullptr;
    const int size = i2d_X509(certs[0].get(), &data);
    if (size <= 0) return "";
    std::string out(reinterpret_cast<const char*>(data), static_cast<std::size_t>(size));
    OPENSSL_free(data);
    return out;
}

bool loadCertificate(const CertificateAndKey& pem, LoadedCertificate* out) {
    std::vector<X509Ptr> certs = readCertificates(pem.certificate);
    BioPtr bio = memoryBio(pem.private_key);
    if (certs.empty() || !bio) return false;
    const std::string none;
    Password password{&none};
    KeyPtr key(PEM_read_bio_PrivateKey(bio.get(), nullptr, givePassword, &password));
    const bool ok = key && X509_check_private_key(certs[0].get(), key.get()) == 1;
    ERR_clear_error();
    if (!ok) return false;
    out->certificate = std::move(certs[0]);
    out->key = std::move(key);
    out->chain.assign(std::make_move_iterator(certs.begin() + 1),
                      std::make_move_iterator(certs.end()));
    return true;
}

bool tlsSupported() { return true; }

void initTls() {
    static std::once_flag once;
    std::call_once(once, [] {
        OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr);
        OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr);
    });
}

Status describeCertificate(const std::string& pem, CertificateInfo* out) {
    initTls();
    const std::vector<X509Ptr> certs = readCertificates(pem);
    if (certs.empty() || !describe(certs[0].get(), out)) {
        ERR_clear_error();
        return Status(StatusCode::kInvalidArgument, "not a certificate in PEM format");
    }
    return Status::Ok();
}

Status generateCertificate(const CertificateRequest& request, CertificateAndKey* out) {
    initTls();
    const auto fail = [] {
        return Status(StatusCode::kInternal, "cannot generate a certificate: " + opensslError());
    };
    for (const auto& name : request.names) {
        if (!isCertificateName(name))
            return Status(StatusCode::kInvalidArgument, "bad name for a certificate: " + name);
    }
    KeyPtr key(EVP_RSA_gen(request.for_opcua ? 2048u : 3072u));
    X509Ptr cert(X509_new());
    if (!key || !cert) return fail();
    unsigned char serial[16];
    if (RAND_bytes(serial, sizeof(serial)) != 1) return fail();
    serial[0] = static_cast<unsigned char>((serial[0] & 0x7F) | 0x40);  // 正数，长度固定
    BIGNUM* number = BN_bin2bn(serial, sizeof(serial), nullptr);
    const bool serial_ok =
        number != nullptr && BN_to_ASN1_INTEGER(number, X509_get_serialNumber(cert.get()));
    BN_free(number);
    const std::time_t now = std::chrono::system_clock::to_time_t(request.now);
    const std::string cn = commonName(request.common_name);
    X509_NAME* subject = X509_get_subject_name(cert.get());
    const bool ok =
        serial_ok && X509_set_version(cert.get(), X509_VERSION_3) == 1 &&
        // 从昨天起：别的电脑的时钟慢一点也认。
        X509_time_adj_ex(X509_getm_notBefore(cert.get()), -1, 0, const_cast<std::time_t*>(&now)) &&
        X509_time_adj_ex(X509_getm_notAfter(cert.get()), kValidDays, 0,
                         const_cast<std::time_t*>(&now)) &&
        X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8,
                                   reinterpret_cast<const unsigned char*>(cn.data()),
                                   static_cast<int>(cn.size()), -1, 0) == 1 &&
        X509_NAME_add_entry_by_txt(subject, "O", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("OpenInspect"), -1, -1,
                                   0) == 1 &&
        X509_set_issuer_name(cert.get(), subject) == 1 &&
        X509_set_pubkey(cert.get(), key.get()) == 1 &&
        addExtension(cert.get(), NID_basic_constraints, "critical,CA:FALSE") &&
        addExtension(cert.get(), NID_key_usage,
                     request.for_opcua ? "critical,digitalSignature,nonRepudiation,keyEncipherment,"
                                         "dataEncipherment,keyCertSign"
                                       : "critical,digitalSignature,keyEncipherment") &&
        addExtension(cert.get(), NID_ext_key_usage,
                     request.for_opcua ? "serverAuth,clientAuth" : "serverAuth") &&
        addExtension(cert.get(), NID_subject_key_identifier, "hash") &&
        addNames(cert.get(), request) && X509_sign(cert.get(), key.get(), EVP_sha256()) > 0;
    if (!ok) return fail();
    CertificateAndKey pem;
    pem.certificate = pemFromX509(cert.get());
    pem.private_key = keyPem(key.get());
    if (pem.certificate.empty() || pem.private_key.empty()) return fail();
    *out = std::move(pem);
    return Status::Ok();
}

Status importPemCertificate(const std::string& certificate, const std::string& private_key,
                            const std::string& password, std::chrono::system_clock::time_point now,
                            CertificateAndKey* out, std::string* reason) {
    initTls();
    std::vector<X509Ptr> certs = readCertificates(certificate);
    if (certs.empty()) {
        return refuse(reason, "bad_certificate", "no certificate in PEM format found");
    }
    BioPtr bio = memoryBio(private_key);
    Password given{&password};
    KeyPtr key(bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, givePassword, &given) : nullptr);
    if (!key) {
        const std::string error = opensslError();
        if (given.asked) {
            return refuse(reason, "bad_password",
                          password.empty() ? "the private key needs a password"
                                           : "wrong password for the private key (" + error + ")");
        }
        return refuse(reason, "bad_certificate", "no private key in PEM format found");
    }
    LoadedCertificate loaded;
    loaded.certificate = std::move(certs[0]);
    loaded.key = std::move(key);
    loaded.chain.assign(std::make_move_iterator(certs.begin() + 1),
                        std::make_move_iterator(certs.end()));
    return finishImport(loaded, now, out, reason);
}

Status importPkcs12(const std::string& bytes, const std::string& password,
                    std::chrono::system_clock::time_point now, CertificateAndKey* out,
                    std::string* reason) {
    initTls();
    BioPtr bio = memoryBio(bytes);
    std::unique_ptr<PKCS12, void (*)(PKCS12*)> file(
        bio ? d2i_PKCS12_bio(bio.get(), nullptr) : nullptr, PKCS12_free);
    if (!file) {
        ERR_clear_error();
        return refuse(reason, "bad_certificate", "not a .pfx or .p12 file");
    }
    // 没有密码的文件有两种写法：空字符串，或者干脆没有。
    const char* text = password.c_str();
    if (PKCS12_mac_present(file.get()) && PKCS12_verify_mac(file.get(), text, -1) != 1) {
        text = nullptr;
        if (!password.empty() || PKCS12_verify_mac(file.get(), nullptr, 0) != 1) {
            const std::string error = opensslError();
            return refuse(reason, "bad_password",
                          password.empty() ? "the file needs a password"
                                           : "wrong password for the file (" + error + ")");
        }
    }
    ERR_clear_error();
    EVP_PKEY* raw_key = nullptr;
    X509* raw_cert = nullptr;
    STACK_OF(X509)* raw_chain = nullptr;
    const int ok = PKCS12_parse(file.get(), text, &raw_key, &raw_cert, &raw_chain);
    LoadedCertificate loaded;
    loaded.key.reset(raw_key);
    loaded.certificate.reset(raw_cert);
    while (raw_chain != nullptr && sk_X509_num(raw_chain) > 0) {
        loaded.chain.emplace_back(sk_X509_shift(raw_chain));
    }
    sk_X509_free(raw_chain);
    if (ok != 1) {
        const unsigned long code = ERR_peek_error();
        const bool old_cipher = ERR_GET_REASON(code) == ERR_R_UNSUPPORTED ||
                                ERR_GET_REASON(code) == EVP_R_UNSUPPORTED_ALGORITHM;
        const std::string error = opensslError();
        return refuse(reason, "bad_certificate",
                      old_cipher ? "the file uses outdated encryption (RC2 or RC4), export it "
                                   "again with AES-256"
                                 : "cannot read the file: " + error);
    }
    if (!loaded.certificate || !loaded.key) {
        return refuse(reason, "bad_certificate",
                      "the file has no certificate with its private key");
    }
    // 有的软件把自己的证书在中间证书里又放了一份。
    X509* own = loaded.certificate.get();
    loaded.chain.erase(
        std::remove_if(loaded.chain.begin(), loaded.chain.end(),
                       [own](const X509Ptr& c) { return X509_cmp(c.get(), own) == 0; }),
        loaded.chain.end());
    return finishImport(loaded, now, out, reason);
}

#endif

}  // namespace station
}  // namespace oi
