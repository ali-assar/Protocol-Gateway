/*
 * tls_openssl.c
 *
 * TLS API for TCP/IP protocol stacks
 *
 * Copyright 2024
 *
 * Implementation of the TLS abstraction layer for OpenSSL
 *
 */

// Windows + OpenSSL static: include applink FIRST to bridge CRT for file I/O
#if defined(_WIN32) && defined(_MSC_VER)
#include <openssl/applink.c>
#endif

#if defined(_WIN32)
#include <winsock2.h>
#endif

#include <string.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/pem.h>
#include <openssl/evp.h>
#include <openssl/bio.h>
#include <time.h>

#include "tls_socket.h"
#include "hal_thread.h"
#include "lib_memory.h"
#include "hal_time.h"
#include "linked_list.h"

#define SEC_EVENT_ALARM 2
#define SEC_EVENT_WARNING 1
#define SEC_EVENT_INFO 0

#ifndef CONFIG_DEBUG_TLS
#define CONFIG_DEBUG_TLS 0
#endif

#if (CONFIG_DEBUG_TLS == 1)
#define DEBUG_PRINT(appId, fmt, ...) fprintf(stderr, "%s: " fmt, appId, ## __VA_ARGS__)
#else
#define DEBUG_PRINT(fmt, ...) do {} while(0)
#endif

struct sTLSConfiguration {
    SSL_CTX* ctx;
    X509_STORE* store;
    X509* ownCertificate;
    EVP_PKEY* ownKey;
    X509_CRL* crl;
    
    LinkedList /* <X509*> */ allowedCertificates;
    
    bool chainValidation;
    bool allowOnlyKnownCertificates;
    bool timeValidation;
    int minKeyLengthInBits;
    int maxCertificateSizeInBytes;
    
    /* TLS session renegotiation interval in milliseconds */
    int renegotiationTimeInMs;
    
    /* TLS minimum version allowed (default: TLS_VERSION_TLS_1_2) */
    TLSConfigVersion minVersion;
    
    /* TLS maximum version allowed (default: TLS_VERSION_NOT_SELECTED) */
    TLSConfigVersion maxVersion;
    
    TLSConfiguration_EventHandler eventHandler;
    void* eventHandlerParameter;
    
    /* time of the last CRL update */
    uint64_t crlUpdated;
    
    bool setupComplete;
    bool isClientMode;
    
    bool useSessionResumption;
    int sessionResumptionInterval; /* session resumption interval in seconds */
    
    int* ciphersuites;
    int maxCiphersuites;
    int cipherSuiteCount;
    bool cipherSuiteConfigured;
};

struct sTLSSocket {
    SSL* ssl;
    Socket socket;
    TLSConfiguration tlsConfig;
    bool storePeerCert;
    uint8_t* peerCert;
    int peerCertLength;
    
    /* time of last session renegotiation (used to calculate next renegotiation time) */
    uint64_t lastRenegotiationTime;
    
    /* time of the last CRL update */
    uint64_t crlUpdated;
    int policyEventCode;
};

static void
raiseSecurityEvent(TLSConfiguration config, TLSEventLevel eventCategory, int eventCode, const char* message, TLSSocket socket)
{
    if (config && config->eventHandler) {
        config->eventHandler(config->eventHandlerParameter, eventCategory, eventCode, message, (TLSConnection)socket);
    }
}

static int
verifyCertificateCallback(int preverify_ok, X509_STORE_CTX* ctx)
{
    /* OpenSSL stores the SSL* in the store ctx at this index, NOT our pointer.
     * We store our TLSSocket in the SSL's ex_data (in TLSSocket_create). */
    int idx = SSL_get_ex_data_X509_STORE_CTX_idx();
    SSL* ssl = (SSL*)X509_STORE_CTX_get_ex_data(ctx, idx);
    if (!ssl) return 0;
    TLSSocket self = (TLSSocket)SSL_get_ex_data(ssl, idx);
    if (!self || !self->tlsConfig) {
        return 0;
    }
    
    TLSConfiguration config = self->tlsConfig;
    X509* cert = X509_STORE_CTX_get_current_cert(ctx);
    
    if (!cert) {
        return 0;
    }
    
    /* Keep local policy checks active even when chain validation is disabled. */
    if (config->chainValidation == false) {
        X509_STORE_CTX_set_error(ctx, X509_V_OK);
        preverify_ok = 1;
    }

    if (config->maxCertificateSizeInBytes > 0 &&
        i2d_X509(cert, NULL) > config->maxCertificateSizeInBytes) {
        self->policyEventCode = TLS_EVENT_CODE_ALM_CERT_SIZE_EXCEEDED;
        X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }

    if (config->minKeyLengthInBits > 0) {
        EVP_PKEY* publicKey = X509_get_pubkey(cert);
        int keyBits = publicKey ? EVP_PKEY_bits(publicKey) : 0;
        if (publicKey) EVP_PKEY_free(publicKey);
        if (keyBits < config->minKeyLengthInBits) {
            self->policyEventCode = TLS_EVENT_CODE_ALM_INSUFFICIENT_KEY_LENGTH;
            X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
            return 0;
        }
    }

    if (config->timeValidation) {
        const ASN1_TIME* nb = X509_get_notBefore(cert);
        const ASN1_TIME* na = X509_get_notAfter(cert);
        time_t now = time(NULL);
        if ((nb && X509_cmp_time(nb, &now) > 0) ||
            (na && X509_cmp_time(na, &now) < 0))
            return 0;
    }

    /* Check if certificate is in allowed list */
    if (config->allowOnlyKnownCertificates && X509_STORE_CTX_get_error_depth(ctx) == 0) {
        bool found = false;
        LinkedList certList = config->allowedCertificates;
        if (certList) {
            LinkedList certEntry = LinkedList_getNext(certList);
            while (certEntry) {
                X509* allowedCert = (X509*)LinkedList_getData(certEntry);
                if (allowedCert && X509_cmp(cert, allowedCert) == 0) {
                    found = true;
                    break;
                }
                certEntry = LinkedList_getNext(certEntry);
            }
        }
        
        if (!found) {
            /* Do not call raiseSecurityEvent here - callback runs inside SSL_connect and must not invoke C++ code */
            return 0;
        }
    }
    
    if (!preverify_ok) {
        /* Do not call raiseSecurityEvent here - callback runs inside SSL_connect and must not invoke C++ code.
         * createSecurityEvents() is called after handshake failure with verify result. */
        (void)config;
        (void)self;
    }
    
    return preverify_ok;
}

static void
createSecurityEvents(TLSConfiguration configuration, int ssl_error, long verify_result, TLSSocket self, unsigned long openssl_err)
{
    char error_buf[512];

    if (self && self->policyEventCode) {
        raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, self->policyEventCode,
                           "Alarm: peer certificate violates local policy", self);
        self->policyEventCode = 0;
    }
    
    if (verify_result != X509_V_OK) {
        switch (verify_result) {
            case X509_V_ERR_CERT_HAS_EXPIRED:
                raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_EXPIRED, 
                                 "Alarm: expired certificate", self);
                raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                                 "Alarm: Certificate verification failed", self);
                break;
            case X509_V_ERR_CERT_REVOKED:
                raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_REVOKED, 
                                 "Alarm: revoked certificate", self);
                raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                                 "Alarm: Certificate verification failed", self);
                break;
            case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
            case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
            case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
            case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
                raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CA_CERT_NOT_AVAILABLE, 
                                 "Alarm: Certificate validation: CA certificate not available", self);
                break;
            default:
                raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED, 
                                 "Alarm: Certificate verification failed", self);
                break;
        }
    }
    
    if (ssl_error != SSL_ERROR_NONE) {
        /* Build detailed error message with both SSL error type and OpenSSL error details */
        const char* ssl_error_type = "unknown";
        switch (ssl_error) {
            case SSL_ERROR_SSL: ssl_error_type = "SSL protocol error"; break;
            case SSL_ERROR_WANT_READ: ssl_error_type = "want read"; break;
            case SSL_ERROR_WANT_WRITE: ssl_error_type = "want write"; break;
            case SSL_ERROR_SYSCALL: ssl_error_type = "syscall error"; break;
            case SSL_ERROR_ZERO_RETURN: ssl_error_type = "connection closed"; break;
        }
        
        if (openssl_err != 0) {
            char openssl_error_str[256];
            ERR_error_string_n(openssl_err, openssl_error_str, sizeof(openssl_error_str));
            snprintf(error_buf, sizeof(error_buf), "Alarm: handshake failed (%s): %s", 
                     ssl_error_type, openssl_error_str);
        } else {
            /* For syscall errors with no OpenSSL error, check errno */
            if (ssl_error == SSL_ERROR_SYSCALL) {
                #ifdef _WIN32
                int sock_err = WSAGetLastError();
                snprintf(error_buf, sizeof(error_buf), "Alarm: handshake failed (%s) - WSA error: %d", 
                         ssl_error_type, sock_err);
                #else
                snprintf(error_buf, sizeof(error_buf), "Alarm: handshake failed (%s) - errno: %d", 
                         ssl_error_type, errno);
                #endif
            } else {
                snprintf(error_buf, sizeof(error_buf), "Alarm: handshake failed (%s)", ssl_error_type);
            }
        }
        
        int eventCode = TLS_EVENT_CODE_ALM_HANDSHAKE_FAILED_UNKNOWN_REASON;
        if (openssl_err && ERR_GET_LIB(openssl_err) == ERR_LIB_SSL) {
            int reason = ERR_GET_REASON(openssl_err);
            if (reason == SSL_R_NO_SHARED_CIPHER) {
                eventCode = configuration->cipherSuiteConfigured
                    ? TLS_EVENT_CODE_ALM_NO_CIPHER
                    : TLS_EVENT_CODE_ALM_ALGO_NOT_SUPPORTED;
            }
#ifdef SSL_R_NO_CIPHERS_AVAILABLE
            else if (reason == SSL_R_NO_CIPHERS_AVAILABLE)
                eventCode = TLS_EVENT_CODE_ALM_NO_CIPHER;
#endif
#ifdef SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE
            if (reason == SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE)
                eventCode = TLS_EVENT_CODE_ALM_CERT_UNAVAILABLE;
#endif
        }
        raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT, eventCode,
                         error_buf, self);
    }
}

static TLSConfigVersion
getTLSVersion(int version)
{
    switch (version) {
        case TLS1_VERSION:
            return TLS_VERSION_TLS_1_0;
        case TLS1_1_VERSION:
            return TLS_VERSION_TLS_1_1;
        case TLS1_2_VERSION:
            return TLS_VERSION_TLS_1_2;
        case TLS1_3_VERSION:
            return TLS_VERSION_TLS_1_3;
        default:
            return TLS_VERSION_NOT_SELECTED;
    }
}

static int
getOpenSSLVersion(TLSConfigVersion version)
{
    switch (version) {
        case TLS_VERSION_TLS_1_0:
            return TLS1_VERSION;
        case TLS_VERSION_TLS_1_1:
            return TLS1_1_VERSION;
        case TLS_VERSION_TLS_1_2:
            return TLS1_2_VERSION;
        case TLS_VERSION_TLS_1_3:
            return TLS1_3_VERSION;
        default:
            return 0;
    }
}

static int
bioSocketWrite(BIO* bio, const char* buf, int len)
{
    Socket socket = (Socket)BIO_get_data(bio);
    if (!socket) return -1;
    BIO_clear_retry_flags(bio);
    int ret = Socket_write(socket, (uint8_t*)buf, len);
    /* Socket_write returns 0 on would-block (e.g. WSAEWOULDBLOCK on Windows).
     * OpenSSL requires BIO_set_retry_write() so SSL_get_error returns SSL_ERROR_WANT_WRITE. */
    if (ret == 0) {
        BIO_set_retry_write(bio);
        return -1;
    }
    if (ret < 0) {
        printf("[TLS] BIO write: Socket_write=-1 (error/closed) -> SSL will report SYSCALL\n");
        fflush(stdout);
    }
    return ret;
}

static int
bioSocketRead(BIO* bio, char* buf, int len)
{
    Socket socket = (Socket)BIO_get_data(bio);
    if (!socket) return -1;
    BIO_clear_retry_flags(bio);
    int ret = Socket_read(socket, (uint8_t*)buf, len);
    /* Socket_read returns 0 on would-block (e.g. WSAEWOULDBLOCK on Windows).
     * OpenSSL requires BIO_set_retry_read() so SSL_get_error returns SSL_ERROR_WANT_READ;
     * otherwise OpenSSL treats -1 as fatal and returns SSL_ERROR_SYSCALL. */
    if (ret == 0) {
        BIO_set_retry_read(bio);
        return -1;
    }
    if (ret < 0) {
#if defined(_WIN32)
        {
            int wsa = (int)WSAGetLastError();
            /* 0 = often after recv() returned 0 (peer closed); 10054 = WSAECONNRESET (peer RST) */
            printf("[TLS] BIO read: Socket_read=-1, WSA error: %d (0=peer closed, 10054=RST)\n", wsa);
        }
#else
        printf("[TLS] BIO read: Socket_read=-1 (peer closed or error)\n");
#endif
        fflush(stdout);
    }
    return (ret < 0) ? -1 : ret;
}

static long
bioSocketCtrl(BIO* bio, int cmd, long num, void* ptr)
{
    (void)num;
    (void)ptr;
    
    switch (cmd) {
        case BIO_CTRL_FLUSH:
            return 1;
        default:
            return 0;
    }
}

static BIO_METHOD*
createBioMethod(void)
{
    static BIO_METHOD* method = NULL;
    if (!method) {
        method = BIO_meth_new(BIO_TYPE_SOCKET, "socket");
        if (method) {
            BIO_meth_set_write(method, bioSocketWrite);
            BIO_meth_set_read(method, bioSocketRead);
            BIO_meth_set_ctrl(method, bioSocketCtrl);
            BIO_meth_set_destroy(method, NULL);
            BIO_meth_set_create(method, NULL);
        }
    }
    return method;
}

TLSConfiguration
TLSConfiguration_create(void)
{
    TLSConfiguration self = (TLSConfiguration)GLOBAL_CALLOC(1, sizeof(struct sTLSConfiguration));
    
    if (self) {
        /* Initialize OpenSSL */
        SSL_library_init();
        SSL_load_error_strings();
        OpenSSL_add_all_algorithms();
        
        /* Create SSL context - default to server mode, will be changed to client if needed */
        self->ctx = SSL_CTX_new(TLS_server_method());
        if (!self->ctx) {
            GLOBAL_FREEMEM(self);
            return NULL;
        }
        
        /* Create X509 store for CA certificates */
        self->store = X509_STORE_new();
        if (!self->store) {
            SSL_CTX_free(self->ctx);
            GLOBAL_FREEMEM(self);
            return NULL;
        }
        
        /* Set the store in SSL_CTX (OpenSSL 3.x way) */
        SSL_CTX_set_cert_store(self->ctx, self->store);
        /* Permit 1024-bit peer certificates to reach our configurable key-length
         * policy; OpenSSL's default security level rejects them first. */
        SSL_CTX_set_security_level(self->ctx, 1);
        
        /* Set default options */
        SSL_CTX_set_options(self->ctx, SSL_OP_ALL | SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
        SSL_CTX_set_verify(self->ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
        
        self->minVersion = TLS_VERSION_TLS_1_2;
        self->maxVersion = TLS_VERSION_NOT_SELECTED;
        
        self->renegotiationTimeInMs = -1; /* no automatic renegotiation */
        
        self->allowedCertificates = LinkedList_create();
        
        /* default behavior is to allow all certificates that are signed by the CA */
        self->chainValidation = true;
        self->allowOnlyKnownCertificates = false;
        
        /* default behaviour is to check for valid-from and expiration times */
        self->timeValidation = true;
        self->minKeyLengthInBits = 1024;
        self->maxCertificateSizeInBytes = 8192;
        self->setupComplete = false;
        self->isClientMode = false;
        
        self->eventHandler = NULL;
        self->eventHandlerParameter = NULL;
        
        self->useSessionResumption = true;
        self->sessionResumptionInterval = 21600; /* default value: 6h */
        
        self->ciphersuites = (int*)GLOBAL_CALLOC(20, sizeof(int));
        if (self->ciphersuites) {
            self->maxCiphersuites = 20;
            /* Clear ciphersuites list - OpenSSL will use defaults */
            self->ciphersuites[0] = 0;
        }
    }
    
    return self;
}

void
TLSConfiguration_setClientMode(TLSConfiguration self)
{
    if (self && self->ctx &&
        SSL_CTX_set_ssl_version(self->ctx, TLS_client_method()) == 1) {
        /* Reuse the context so loaded CA certificates, the client identity,
         * TLS limits, and cipher settings survive the mode switch. */
        SSL_CTX_set_verify(self->ctx, SSL_VERIFY_PEER, NULL);
        self->isClientMode = true;
    }
}

void
TLSConfiguration_enableSessionResumption(TLSConfiguration self, bool enable)
{
    if (self) {
        self->useSessionResumption = enable;
    }
}

void
TLSConfiguration_setSessionResumptionInterval(TLSConfiguration self, int intervalInSeconds)
{
    if (self) {
        self->sessionResumptionInterval = intervalInSeconds;
    }
}

void
TLSConfiguration_setEventHandler(TLSConfiguration self, TLSConfiguration_EventHandler handler, void* parameter)
{
    if (self) {
        self->eventHandler = handler;
        self->eventHandlerParameter = parameter;
    }
}

void
TLSConfiguration_setMinTlsVersion(TLSConfiguration self, TLSConfigVersion version)
{
    if (self && self->ctx) {
        self->minVersion = version;
        int min_ver = getOpenSSLVersion(version);
        if (min_ver > 0) {
            SSL_CTX_set_min_proto_version(self->ctx, min_ver);
        }
    }
}

void
TLSConfiguration_setMaxTlsVersion(TLSConfiguration self, TLSConfigVersion version)
{
    if (self && self->ctx) {
        self->maxVersion = version;
        int max_ver = getOpenSSLVersion(version);
        if (max_ver > 0) {
            SSL_CTX_set_max_proto_version(self->ctx, max_ver);
        }
    }
}

void
TLSConfiguration_setMinimumKeyLength(TLSConfiguration self, int keyLengthInBits)
{
    if (self) self->minKeyLengthInBits = keyLengthInBits == 0 ? 2048 : keyLengthInBits;
}

void
TLSConfiguration_setMaxCertificateSize(TLSConfiguration self, int maxSizeInBytes)
{
    if (self) self->maxCertificateSizeInBytes = maxSizeInBytes == 0 ? 8192 : maxSizeInBytes;
}

void
TLSConfiguration_setChainValidation(TLSConfiguration self, bool value)
{
    if (self) {
        self->chainValidation = value;
    }
}

void
TLSConfiguration_setTimeValidation(TLSConfiguration self, bool value)
{
    if (self) {
        self->timeValidation = value;
    }
}

void
TLSConfiguration_setAllowOnlyKnownCertificates(TLSConfiguration self, bool value)
{
    if (self) {
        self->allowOnlyKnownCertificates = value;
    }
}

bool
TLSConfiguration_setOwnCertificate(TLSConfiguration self, uint8_t* certificate, int certLen)
{
    if (!self || !self->ctx || !certificate) return false;
    
    BIO* bio = BIO_new_mem_buf(certificate, certLen);
    if (!bio) return false;
    
    X509* cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free(bio);
    
    if (!cert) return false;
    
    if (self->ownCertificate) {
        X509_free(self->ownCertificate);
    }
    self->ownCertificate = cert;
    
    if (self->ownKey) {
        SSL_CTX_use_certificate(self->ctx, cert);
        SSL_CTX_use_PrivateKey(self->ctx, self->ownKey);
        SSL_CTX_check_private_key(self->ctx);
    }
    
    return true;
}

bool
TLSConfiguration_setOwnCertificateFromFile(TLSConfiguration self, const char* filename)
{
    if (!self || !self->ctx || !filename) return false;
    
    FILE* fp = fopen(filename, "r");
    if (!fp) return false;
    
    X509* cert = PEM_read_X509(fp, NULL, NULL, NULL);
    fclose(fp);
    
    if (!cert) return false;
    
    if (self->ownCertificate) {
        X509_free(self->ownCertificate);
    }
    self->ownCertificate = cert;
    
    if (self->ownKey) {
        SSL_CTX_use_certificate(self->ctx, cert);
        SSL_CTX_use_PrivateKey(self->ctx, self->ownKey);
        SSL_CTX_check_private_key(self->ctx);
    }
    
    return true;
}

bool
TLSConfiguration_setOwnKey(TLSConfiguration self, uint8_t* key, int keyLen, const char* keyPassword)
{
    if (!self || !self->ctx || !key) return false;
    
    BIO* bio = BIO_new_mem_buf(key, keyLen);
    if (!bio) return false;
    
    EVP_PKEY* pkey = PEM_read_bio_PrivateKey(bio, NULL, NULL, (void*)keyPassword);
    BIO_free(bio);
    
    if (!pkey) return false;
    
    if (self->ownKey) {
        EVP_PKEY_free(self->ownKey);
    }
    self->ownKey = pkey;
    
    if (self->ownCertificate) {
        SSL_CTX_use_certificate(self->ctx, self->ownCertificate);
        SSL_CTX_use_PrivateKey(self->ctx, pkey);
        SSL_CTX_check_private_key(self->ctx);
    }
    
    return true;
}

bool
TLSConfiguration_setOwnKeyFromFile(TLSConfiguration self, const char* filename, const char* keyPassword)
{
    if (!self || !self->ctx || !filename) return false;
    
    FILE* fp = fopen(filename, "r");
    if (!fp) return false;
    
    EVP_PKEY* pkey = PEM_read_PrivateKey(fp, NULL, NULL, (void*)keyPassword);
    fclose(fp);
    
    if (!pkey) return false;
    
    if (self->ownKey) {
        EVP_PKEY_free(self->ownKey);
    }
    self->ownKey = pkey;
    
    if (self->ownCertificate) {
        SSL_CTX_use_certificate(self->ctx, self->ownCertificate);
        SSL_CTX_use_PrivateKey(self->ctx, pkey);
        SSL_CTX_check_private_key(self->ctx);
    }
    
    return true;
}

bool
TLSConfiguration_addAllowedCertificate(TLSConfiguration self, uint8_t* certificate, int certLen)
{
    if (!self || !certificate) return false;
    
    BIO* bio = BIO_new_mem_buf(certificate, certLen);
    if (!bio) return false;
    
    X509* cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free(bio);
    
    if (!cert) return false;
    
    LinkedList_add(self->allowedCertificates, cert);
    return true;
}

bool
TLSConfiguration_addAllowedCertificateFromFile(TLSConfiguration self, const char* filename)
{
    if (!self || !filename) return false;
    
    FILE* fp = fopen(filename, "r");
    if (!fp) return false;
    
    X509* cert = PEM_read_X509(fp, NULL, NULL, NULL);
    fclose(fp);
    
    if (!cert) return false;
    
    LinkedList_add(self->allowedCertificates, cert);
    return true;
}

bool
TLSConfiguration_addCACertificate(TLSConfiguration self, uint8_t* certificate, int certLen)
{
    if (!self || !self->store || !certificate) return false;
    
    BIO* bio = BIO_new_mem_buf(certificate, certLen);
    if (!bio) return false;
    
    X509* cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free(bio);
    
    if (!cert) return false;
    
    int ret = X509_STORE_add_cert(self->store, cert);
    X509_free(cert);
    
    if (ret && self->ctx) {
        // OpenSSL 3.x: Store is already set in SSL_CTX, no need to set again
        // Certificates added to store are automatically available
    }
    
    return (ret == 1);
}

bool
TLSConfiguration_addCACertificateFromFile(TLSConfiguration self, const char* filename)
{
    if (!self || !self->store || !filename) return false;
    
    FILE* fp = fopen(filename, "r");
    if (!fp) return false;
    
    X509* cert = PEM_read_X509(fp, NULL, NULL, NULL);
    fclose(fp);
    
    if (!cert) return false;
    
    int ret = X509_STORE_add_cert(self->store, cert);
    X509_free(cert);
    
    if (ret && self->ctx) {
        // OpenSSL 3.x: Store is already set in SSL_CTX
        // Also use the file-based API for better compatibility
        SSL_CTX_load_verify_file(self->ctx, filename);
    }
    
    return (ret == 1);
}

bool
TLSConfiguration_addCRL(TLSConfiguration self, uint8_t* crl, int crlLen)
{
    if (!self || !self->store || !crl) return false;
    
    BIO* bio = BIO_new_mem_buf(crl, crlLen);
    if (!bio) return false;
    
    X509_CRL* crl_obj = PEM_read_bio_X509_CRL(bio, NULL, NULL, NULL);
    BIO_free(bio);
    
    if (!crl_obj) return false;
    
    int ret = X509_STORE_add_crl(self->store, crl_obj);
    X509_CRL_free(crl_obj);
    
    if (ret && self->ctx) {
        // OpenSSL 3.x: Store is already set in SSL_CTX, just update flags
        X509_STORE_set_flags(self->store, X509_V_FLAG_CRL_CHECK);
        self->crlUpdated = Hal_getTimeInMs();
    }
    
    return (ret == 1);
}

bool
TLSConfiguration_addCRLFromFile(TLSConfiguration self, const char* filename)
{
    if (!self || !self->store || !filename) return false;
    
    FILE* fp = fopen(filename, "r");
    if (!fp) return false;
    
    X509_CRL* crl = PEM_read_X509_CRL(fp, NULL, NULL, NULL);
    fclose(fp);
    
    if (!crl) return false;
    
    int ret = X509_STORE_add_crl(self->store, crl);
    X509_CRL_free(crl);
    
    if (ret && self->ctx) {
        // OpenSSL 3.x: Store is already set in SSL_CTX, just update flags
        X509_STORE_set_flags(self->store, X509_V_FLAG_CRL_CHECK);
        self->crlUpdated = Hal_getTimeInMs();
    }
    
    return (ret == 1);
}

void
TLSConfiguration_resetCRL(TLSConfiguration self)
{
    if (self && self->store) {
        X509_STORE_set_flags(self->store, 0);
        self->crlUpdated = Hal_getTimeInMs();
    }
}

void
TLSConfiguration_addCipherSuite(TLSConfiguration self, int ciphersuite)
{
    if (!self || !self->ciphersuites) return;
    self->cipherSuiteConfigured = true;
    if (self->cipherSuiteCount < self->maxCiphersuites)
        self->ciphersuites[self->cipherSuiteCount++] = ciphersuite;
}

void
TLSConfiguration_clearCipherSuiteList(TLSConfiguration self)
{
    if (!self) return;
    self->cipherSuiteConfigured = true;
    self->cipherSuiteCount = 0;
}

static bool
applyCipherSuiteList(TLSSocket self)
{
    TLSConfiguration config = self->tlsConfig;
    if (!config->cipherSuiteConfigured) return true;
    if (config->cipherSuiteCount == 0) return false;

    char legacy[2048] = {0};
    char tls13[512] = {0};
    for (int i = 0; i < config->cipherSuiteCount; i++) {
        int id = config->ciphersuites[i];
        unsigned char code[2] = {(unsigned char)(id >> 8), (unsigned char)id};
        const SSL_CIPHER* cipher = SSL_CIPHER_find(self->ssl, code);
        if (!cipher) continue;
        const char* name = SSL_CIPHER_get_name(cipher);
        char* list = (id >= 0x1301 && id <= 0x1305) ? tls13 : legacy;
        size_t capacity = (list == tls13) ? sizeof(tls13) : sizeof(legacy);
        size_t used = strlen(list);
        size_t length = strlen(name);
        if (used + length + 2 >= capacity) return false;
        if (used) list[used++] = ':';
        memcpy(list + used, name, length + 1);
    }

    if (!legacy[0] && !tls13[0]) return false;
    if (legacy[0] && SSL_set_cipher_list(self->ssl, legacy) != 1)
        return false;
    if (SSL_set_ciphersuites(self->ssl, tls13) != 1)
        return false;
    return true;
}

void
TLSConfiguration_setRenegotiationTimeout(TLSConfiguration self, int timeoutInMs)
{
    /* OpenSSL performs the handshake synchronously. The latest upstream
     * mbedTLS 3 adapter also leaves this optional timeout unsupported. */
    (void)self;
    (void)timeoutInMs;
}

void
TLSConfiguration_setRenegotiationTime(TLSConfiguration self, int timeInMs)
{
    if (self) {
        self->renegotiationTimeInMs = timeInMs;
    }
}

static void
TLSConfiguration_setupComplete(TLSConfiguration self)
{
    if (self) {
        self->setupComplete = true;
    }
}

void
TLSConfiguration_destroy(TLSConfiguration self)
{
    if (self) {
        if (self->ctx) {
            SSL_CTX_free(self->ctx);
        }
        if (self->ownCertificate) {
            X509_free(self->ownCertificate);
        }
        if (self->ownKey) {
            EVP_PKEY_free(self->ownKey);
        }
        if (self->crl) {
            X509_CRL_free(self->crl);
        }
        if (self->allowedCertificates) {
            LinkedList certEntry = LinkedList_getNext(self->allowedCertificates);
            while (certEntry) {
                X509* cert = (X509*)LinkedList_getData(certEntry);
                if (cert) {
                    X509_free(cert);
                }
                certEntry = LinkedList_getNext(certEntry);
            }
            LinkedList_destroyStatic(self->allowedCertificates);
        }
        if (self->ciphersuites) {
            GLOBAL_FREEMEM(self->ciphersuites);
        }
        GLOBAL_FREEMEM(self);
    }
}

TLSSocket
TLSSocket_create(Socket socket, TLSConfiguration configuration, bool storeClientCert)
{
    printf("[TLS] >>> TLSSocket_create called\n");
    fflush(stdout);

    if (!socket || !configuration || !configuration->ctx) {
        printf("[TLS] XXX invalid parameters\n");
        fflush(stdout);
        return NULL;
    }
    printf("[TLS] checkpoint 1 params ok\n");
    fflush(stdout);

    TLSSocket self = (TLSSocket)GLOBAL_CALLOC(1, sizeof(struct sTLSSocket));
    if (!self) {
        printf("[TLS] XXX alloc failed\n");
        fflush(stdout);
        return NULL;
    }
    printf("[TLS] checkpoint 2 alloc ok\n");
    fflush(stdout);

    self->socket = socket;
    self->tlsConfig = configuration;
    self->storePeerCert = storeClientCert;
    self->peerCert = NULL;
    self->peerCertLength = 0;

    TLSConfiguration_setupComplete(configuration);

    self->ssl = SSL_new(configuration->ctx);
    if (!self->ssl) {
        GLOBAL_FREEMEM(self);
        return NULL;
    }
    if (!applyCipherSuiteList(self)) {
        raiseSecurityEvent(configuration, TLS_SEC_EVT_INCIDENT,
                           TLS_EVENT_CODE_ALM_NO_CIPHER,
                           "No supported TLS cipher suite configured", self);
        SSL_free(self->ssl);
        GLOBAL_FREEMEM(self);
        return NULL;
    }

    printf("[TLS] checkpoint 3 SSL_new ok\n");
    fflush(stdout);

    /* Explicitly set client cert and key on SSL so server Certificate Request is answered (like openssl s_client) */
    if (configuration->isClientMode && configuration->ownCertificate && configuration->ownKey) {
        if (SSL_use_certificate(self->ssl, configuration->ownCertificate) != 1 ||
            SSL_use_PrivateKey(self->ssl, configuration->ownKey) != 1) {
            printf("[TLS] XXX SSL_use_certificate/PrivateKey failed\n");
            fflush(stdout);
            SSL_free(self->ssl);
            GLOBAL_FREEMEM(self);
            return NULL;
        }
        SSL_check_private_key(self->ssl);
    }

    int verifyMode = SSL_VERIFY_PEER;
    if (!configuration->isClientMode)
        verifyMode |= SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
    SSL_set_verify(self->ssl, verifyMode, verifyCertificateCallback);
    SSL_set_ex_data(self->ssl, SSL_get_ex_data_X509_STORE_CTX_idx(), self);
    printf("[TLS] checkpoint 4 verify callback set\n");
    fflush(stdout);

    BIO_METHOD* bio_method = createBioMethod();
    BIO* bio = BIO_new(bio_method);
    if (!bio) {
        SSL_free(self->ssl);
        GLOBAL_FREEMEM(self);
        return NULL;
    }
    BIO_set_data(bio, socket);
    SSL_set_bio(self->ssl, bio, bio);
    printf("[TLS] checkpoint 5 BIO set\n");
    fflush(stdout);

    /* Set minimum/maximum TLS version */
    if (configuration->minVersion != TLS_VERSION_NOT_SELECTED) {
        int min_ver = getOpenSSLVersion(configuration->minVersion);
        if (min_ver > 0) {
            SSL_set_min_proto_version(self->ssl, min_ver);
        }
    }
    if (configuration->maxVersion != TLS_VERSION_NOT_SELECTED) {
        int max_ver = getOpenSSLVersion(configuration->maxVersion);
        if (max_ver > 0) {
            SSL_set_max_proto_version(self->ssl, max_ver);
        }
    }
    
    self->crlUpdated = configuration->crlUpdated;

    int ret;
    const int MAX_RETRIES = 200;  /* ~10s with 50ms sleep */
    int retries = 0;

    printf("[TLS] checkpoint 6 entering handshake loop\n");
    fflush(stdout);

    while (retries < MAX_RETRIES) {
        if (configuration->isClientMode) {
            ret = SSL_connect(self->ssl);
        } else {
            ret = SSL_accept(self->ssl);
        }

        if (ret > 0) {
            /* Handshake succeeded */
            break;
        }

        {
            int ssl_error = SSL_get_error(self->ssl, ret);
            if (ssl_error != SSL_ERROR_WANT_READ && ssl_error != SSL_ERROR_WANT_WRITE) {
                /* Real error - same as mbedtls: handle and return NULL */
                unsigned long first_openssl_err = ERR_peek_error();
                long verify_result = SSL_get_verify_result(self->ssl);
                createSecurityEvents(configuration, ssl_error, verify_result, self, first_openssl_err);
                SSL_free(self->ssl);
                if (self->peerCert) {
                    GLOBAL_FREEMEM(self->peerCert);
                }
                GLOBAL_FREEMEM(self);
                return NULL;
            }
        }

        Thread_sleep(50);  /* yield like mbedtls loop, avoid tight spin */
        retries++;
    }

    if (ret <= 0) {
        /* Timeout / max retries */
        unsigned long first_openssl_err = ERR_peek_error();
        int ssl_error = SSL_get_error(self->ssl, ret);
        long verify_result = SSL_get_verify_result(self->ssl);
        createSecurityEvents(configuration, ssl_error, verify_result, self, first_openssl_err);
        SSL_free(self->ssl);
        if (self->peerCert) {
            GLOBAL_FREEMEM(self->peerCert);
        }
        GLOBAL_FREEMEM(self);
        return NULL;
    }

    /* In TLS 1.3 the client can finish its local handshake before the server
     * has verified the client certificate. Check briefly for a post-handshake
     * alert so a rejected connection is not reported as established. Peek
     * leaves any application data in OpenSSL's receive buffer. */
    if (configuration->isClientMode && SSL_version(self->ssl) == TLS1_3_VERSION) {
        for (int attempt = 0; attempt < 5; attempt++) {
            unsigned char pendingByte;
            Thread_sleep(20);
            int peekResult = SSL_peek(self->ssl, &pendingByte, 1);
            if (peekResult > 0) break;
            int peekError = SSL_get_error(self->ssl, peekResult);
            if (peekError == SSL_ERROR_WANT_READ || peekError == SSL_ERROR_WANT_WRITE)
                continue;
            createSecurityEvents(configuration, peekError,
                                 SSL_get_verify_result(self->ssl), self, ERR_peek_error());
            SSL_free(self->ssl);
            GLOBAL_FREEMEM(self);
            return NULL;
        }
    }

    /* Store peer certificate if requested */
    if (storeClientCert) {
        X509* peer_cert = SSL_get_peer_certificate(self->ssl);
        if (peer_cert) {
            int cert_len = i2d_X509(peer_cert, NULL);
            if (cert_len > 0) {
                self->peerCert = (uint8_t*)GLOBAL_MALLOC(cert_len);
                if (self->peerCert) {
                    unsigned char* p = self->peerCert;
                    i2d_X509(peer_cert, &p);
                    self->peerCertLength = cert_len;
                }
            }
            X509_free(peer_cert);
        }
    }
    
    self->lastRenegotiationTime = Hal_getTimeInMs();
    
    /* Check TLS version */
    int version = SSL_version(self->ssl);
    if (getTLSVersion(version) < TLS_VERSION_TLS_1_2) {
        raiseSecurityEvent(configuration, TLS_SEC_EVT_WARNING, TLS_EVENT_CODE_WRN_INSECURE_TLS_VERSION, 
                         "Warning: Insecure TLS version", self);
    }
    
    /* Create event that TLS session is established */
    {
        char msg[256];
        const char* cipher = SSL_get_cipher(self->ssl);
        const char* tls_version_str = TLSConfigVersion_toString(getTLSVersion(version));
        snprintf(msg, 255, "Info: TLS HANDSHAKE SUCCESS - Protocol: %s, Cipher: %s", 
                 tls_version_str, cipher ? cipher : "unknown");
        
        /* Log to console so user can see TLS is working */
        printf("[TLS] ✓ HANDSHAKE SUCCESSFUL - %s with cipher %s\n", 
               tls_version_str, cipher ? cipher : "unknown");
        fflush(stdout);
        
        raiseSecurityEvent(configuration, TLS_SEC_EVT_INFO, TLS_EVENT_CODE_INF_SESSION_ESTABLISHED, msg, self);
    }
    
    return self;
}

uint8_t*
TLSSocket_getPeerCertificate(TLSSocket self, int* certSize)
{
    if (!self) return NULL;
    
    if (certSize) {
        *certSize = self->peerCertLength;
    }
    
    return self->peerCert;
}

bool
TLSSocket_performHandshake(TLSSocket self)
{
    if (!self || !self->ssl) return false;
    
    int ret;
    if (self->tlsConfig->isClientMode) {
        ret = SSL_connect(self->ssl);
    } else {
        ret = SSL_accept(self->ssl);
    }
    
    if (ret > 0) {
        int version = SSL_version(self->ssl);
        if (getTLSVersion(version) < TLS_VERSION_TLS_1_2) {
            raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_WARNING, TLS_EVENT_CODE_WRN_INSECURE_TLS_VERSION, 
                             "Warning: Insecure TLS version", self);
        }
        
        raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_INFO, TLS_EVENT_CODE_INF_SESSION_RENEGOTIATION, 
                         "TLS session renegotiation completed", self);
        return true;
    } else {
        raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_WARNING, TLS_EVENT_CODE_INF_SESSION_RENEGOTIATION, 
                         "Alarm: TLS session renegotiation failed", self);
        return false;
    }
}

static void
checkForCRLUpdate(TLSSocket self)
{
    if (!self || !self->tlsConfig) return;
    
    if (self->crlUpdated == self->tlsConfig->crlUpdated) {
        return;
    }
    
    DEBUG_PRINT("TLS", "CRL updated -> refresh CA chain\n");
    
    self->crlUpdated = self->tlsConfig->crlUpdated;
    
    /* IEC TS 62351-100-3 Conformance test 6.2.6 requires that upon CRL update a TLS renegotiation should occur */
    self->lastRenegotiationTime = 0;
}

static bool
startRenegotiationIfRequired(TLSSocket self)
{
    if (!self || !self->tlsConfig) return true;
    
    if (self->tlsConfig->renegotiationTimeInMs <= 0) {
        return true;
    }
    
    if (Hal_getTimeInMs() <= self->lastRenegotiationTime + self->tlsConfig->renegotiationTimeInMs) {
        return true;
    }
    
    raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_INFO, TLS_EVENT_CODE_INF_SESSION_RENEGOTIATION, 
                     "Info: session renegotiation started", self);
    
    if (TLSSocket_performHandshake(self) == false) {
        DEBUG_PRINT("TLS", " renegotiation failed\n");
        return false;
    }
    
    DEBUG_PRINT("TLS", " started renegotiation\n");
    self->lastRenegotiationTime = Hal_getTimeInMs();
    
    return true;
}

int
TLSSocket_read(TLSSocket self, uint8_t* buf, int size)
{
    if (!self || !self->ssl || !buf) return -1;
    
    checkForCRLUpdate(self);
    
    if (startRenegotiationIfRequired(self) == false) {
        return -1;
    }
    
    int len = 0;
    while (len < size) {
        int ret = SSL_read(self->ssl, (char*)(buf + len), size - len);
        if (ret > 0) {
            len += ret;
            continue;
        }
        
        int ssl_error = SSL_get_error(self->ssl, ret);
        switch (ssl_error) {
            case SSL_ERROR_WANT_READ:
            case SSL_ERROR_WANT_WRITE:
                return len; /* Partial read, return what we got */
                
            case SSL_ERROR_ZERO_RETURN:
                DEBUG_PRINT("TLS", " connection was closed gracefully\n");
                return len;
                
            case SSL_ERROR_SYSCALL:
                DEBUG_PRINT("TLS", " connection was reset by peer\n");
                return -1;
                
            default:
                DEBUG_PRINT("TLS", " SSL_read error: %d\n", ssl_error);
                {
                    unsigned long openssl_err = ERR_peek_error();
                    long verify_result = SSL_get_verify_result(self->ssl);
                    createSecurityEvents(self->tlsConfig, ssl_error, verify_result, self, openssl_err);
                }
                return -1;
        }
    }
    
    return len;
}

int
TLSSocket_write(TLSSocket self, uint8_t* buf, int size)
{
    if (!self || !self->ssl || !buf) return -1;
    
    checkForCRLUpdate(self);
    
    if (startRenegotiationIfRequired(self) == false) {
        return -1;
    }
    
    int len = 0;
    while (len < size) {
        int ret = SSL_write(self->ssl, (char*)(buf + len), size - len);
        if (ret > 0) {
            len += ret;
            continue;
        }
        
        int ssl_error = SSL_get_error(self->ssl, ret);
        switch (ssl_error) {
            case SSL_ERROR_WANT_READ:
            case SSL_ERROR_WANT_WRITE:
                return len; /* Partial write, return what we sent */
                
            case SSL_ERROR_ZERO_RETURN:
                DEBUG_PRINT("TLS", " connection was closed gracefully\n");
                return len;
                
            case SSL_ERROR_SYSCALL:
                DEBUG_PRINT("TLS", " connection was reset by peer\n");
                return -1;
                
            default:
                DEBUG_PRINT("TLS", " SSL_write error: %d\n", ssl_error);
                {
                    unsigned long openssl_err = ERR_peek_error();
                    long verify_result = SSL_get_verify_result(self->ssl);
                    createSecurityEvents(self->tlsConfig, ssl_error, verify_result, self, openssl_err);
                }
                return -1;
        }
    }
    
    return len;
}

bool
TLSSocket_tick(TLSSocket self)
{
    if (!self || !self->ssl ||
        (SSL_get_shutdown(self->ssl) & SSL_RECEIVED_SHUTDOWN) != 0)
        return false;

    checkForCRLUpdate(self);
    return startRenegotiationIfRequired(self);
}

void
TLSSocket_close(TLSSocket self)
{
    if (self) {
        if (self->ssl) {
            SSL_shutdown(self->ssl);
            SSL_free(self->ssl);
        }
        
        if (self->peerCert) {
            GLOBAL_FREEMEM(self->peerCert);
        }
        
        GLOBAL_FREEMEM(self);
    }
}

char*
TLSConnection_getPeerAddress(TLSConnection self, char* peerAddrBuf)
{
    TLSSocket socket = (TLSSocket)self;
    
    if (!socket) return NULL;
    
    if (peerAddrBuf == NULL) {
        peerAddrBuf = (char*)GLOBAL_MALLOC(61);
    }
    
    if (peerAddrBuf) {
        return Socket_getPeerAddressStatic(socket->socket, peerAddrBuf);
    } else {
        return NULL;
    }
}

uint8_t*
TLSConnection_getPeerCertificate(TLSConnection self, int* certSize)
{
    TLSSocket socket = (TLSSocket)self;
    
    return TLSSocket_getPeerCertificate(socket, certSize);
}

TLSConfigVersion
TLSConnection_getTLSVersion(TLSConnection self)
{
    TLSSocket socket = (TLSSocket)self;
    
    if (!socket || !socket->ssl) {
        return TLS_VERSION_NOT_SELECTED;
    }
    
    int version = SSL_version(socket->ssl);
    return getTLSVersion(version);
}

const char*
TLSConfigVersion_toString(TLSConfigVersion version)
{
    switch (version) {
        case TLS_VERSION_SSL_3_0:
            return "SSL 3.0";
        case TLS_VERSION_TLS_1_0:
            return "TLS 1.0";
        case TLS_VERSION_TLS_1_1:
            return "TLS 1.1";
        case TLS_VERSION_TLS_1_2:
            return "TLS 1.2";
        case TLS_VERSION_TLS_1_3:
            return "TLS 1.3";
        default:
            return "unknown TLS version";
    }
}
