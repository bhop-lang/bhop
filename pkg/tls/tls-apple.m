#include "tls.h"
#import <Foundation/Foundation.h>
#import <Network/Network.h>
#import <Security/Security.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

// Network callbacks run on queue. The BunnyHopper task owns the operation cursor;
// only the completion mailbox and its one-byte pipe token cross threads.
@interface BhopTlsStream : NSObject {
@public
    dispatch_queue_t queue;
    nw_connection_t conn;
    int input, notify;
    pthread_mutex_t lock;
    bool pending;             // BunnyHopper task only
    bool active, stopping;    // serial queue only
    int terminal;             // serial queue only: error or clean EOF
    bool complete;
    int result;
    dispatch_data_t payload;
}
- (void)finish:(int)value data:(dispatch_data_t)data;
- (void)receive:(uint32_t)cap;
@end

@implementation BhopTlsStream
- (void)dealloc
{
    close(notify);
    close(input);
    pthread_mutex_destroy(&lock);
}

- (void)finish:(int)value data:(dispatch_data_t)data
{
    if (stopping || !active) return;
    active = false;
    pthread_mutex_lock(&lock);
    result = value;
    payload = data;
    complete = true;
    ssize_t n;
    do { n = write(notify, "r", 1); } while (n < 0 && errno == EINTR);
    // There can only be one token, and input remains open even during drop.
    if (n != 1) abort();
    pthread_mutex_unlock(&lock);
}

- (void)receive:(uint32_t)cap
{
    nw_connection_receive(conn, 1, cap, ^(dispatch_data_t data, nw_content_context_t context,
                                         bool complete_message, nw_error_t error) {
        if (self->stopping || !self->active) return;
        if (error) {
            [self finish:-EIO data:nil];
            return;
        }
        bool eof = complete_message && context && nw_content_context_get_is_final(context);
        size_t n = data ? dispatch_data_get_size(data) : 0;
        if (eof) self->terminal = 1;
        if (n || eof) [self finish:(int)n data:data];
        else [self receive:cap];
    });
}
@end

static int socket_error(nw_error_t error)
{
    if (error && nw_error_get_error_domain(error) == nw_error_domain_posix)
        return -nw_error_get_error_code(error);
    return -EPROTO;
}

static int pipe_reader(const int ends[2])
{
    for (unsigned i = 0; i < 2; i++) {
        if (fcntl(ends[i], F_SETFL, O_NONBLOCK) < 0 ||
            fcntl(ends[i], F_SETFD, FD_CLOEXEC) < 0) return -1;
    }
    return fcntl(ends[0], F_DUPFD_CLOEXEC, 0);
}

int bhop_tls_resolve_first(void) { return 0; }

void *bhop_tls_open(const uint8_t *host, size_t len, uint16_t port,
                        const struct native_addr *addr, const uint8_t *alpn, size_t alpn_len,
                        int required, const uint8_t *root, size_t root_len,
                        const uint8_t *hello, size_t hello_len, uint8_t accept, int *ready)
{
    (void)addr;
    @autoreleasepool {
        *ready = -EINVAL;
        if (!len || len > 253) return NULL;
        char name[254], service[6];
        memcpy(name, host, len);
        name[len] = 0;
        snprintf(service, sizeof(service), "%u", (unsigned)port);
        dispatch_queue_t queue = dispatch_queue_create("bhop.tls", DISPATCH_QUEUE_SERIAL);
        NSString *hostname = [NSString stringWithUTF8String:name];
        if (!hostname || alpn_len > 255 || (required && !alpn_len)) return NULL;
        NSString *protocol = [[NSString alloc] initWithBytes:alpn length:alpn_len encoding:NSASCIIStringEncoding];
        if (!protocol) return NULL;
        NSArray *anchors = nil;
        if (root) {
            NSData *der = [NSData dataWithBytes:root length:root_len];
            SecCertificateRef cert = SecCertificateCreateWithData(NULL, (__bridge CFDataRef)der);
            if (!cert) return NULL;
            anchors = @[(__bridge_transfer id)cert];
        }
        nw_endpoint_t endpoint = nw_endpoint_create_host(name, service);
        nw_parameters_configure_protocol_block_t configure = ^(nw_protocol_options_t options) {
            sec_protocol_options_t tls = nw_tls_copy_sec_protocol_options(options);
            sec_protocol_options_set_peer_authentication_required(tls, true);
            sec_protocol_options_set_min_tls_protocol_version(tls, tls_protocol_version_TLSv12);
            if (protocol.length) sec_protocol_options_add_tls_application_protocol(tls, protocol.UTF8String);
            if (anchors) sec_protocol_options_set_verify_block(tls,
                ^(sec_protocol_metadata_t metadata, sec_trust_t peer, sec_protocol_verify_complete_t done) {
                    (void)metadata;
                    SecTrustRef trust = sec_trust_copy_ref(peer);
                    SecPolicyRef policy = SecPolicyCreateSSL(true, (__bridge CFStringRef)hostname);
                    bool ok = trust && policy && SecTrustSetPolicies(trust, policy) == errSecSuccess &&
                        SecTrustSetAnchorCertificates(trust, (__bridge CFArrayRef)anchors) == errSecSuccess &&
                        SecTrustSetAnchorCertificatesOnly(trust, true) == errSecSuccess &&
                        SecTrustSetNetworkFetchAllowed(trust, false) == errSecSuccess &&
                        SecTrustEvaluateWithError(trust, NULL);
                    if (policy) CFRelease(policy);
                    if (trust) CFRelease(trust);
                    done(ok);
                }, queue);
        };
        nw_parameters_t params;
        if (!hello_len) {
            params = nw_parameters_create_secure_tcp(configure, NW_PARAMETERS_DEFAULT_CONFIGURATION);
        } else {
            // Network.framework owns the TCP connection. Insert the verified TLS
            // protocol above a fixed preamble framer before it becomes ready.
            NSData *request = [NSData dataWithBytes:hello length:hello_len];
            params = nw_parameters_create_secure_tcp(NW_PARAMETERS_DISABLE_PROTOCOL, NW_PARAMETERS_DEFAULT_CONFIGURATION);
            nw_protocol_definition_t definition = nw_framer_create_definition("bhop.tls.preamble",
                NW_FRAMER_CREATE_FLAGS_DEFAULT, ^nw_framer_start_result_t(nw_framer_t framer) {
                    nw_framer_set_input_handler(framer, ^size_t(nw_framer_t f) {
                        __block bool approved = false;
                        bool parsed = nw_framer_parse_input(f, 1, 1, NULL,
                            ^size_t(uint8_t *bytes, size_t length, bool complete) {
                                approved = length == 1 && bytes && bytes[0] == accept && !complete;
                                return length;
                            });
                        if (!parsed) return 1;
                        if (!approved) { nw_framer_mark_failed_with_error(f, EPROTO); return 0; }
                        nw_protocol_options_t security = nw_tls_create_options();
                        configure(security);
                        if (!nw_framer_prepend_application_protocol(f, security)) {
                            nw_framer_mark_failed_with_error(f, EPROTO);
                            return 0;
                        }
                        nw_framer_pass_through_input(f);
                        nw_framer_pass_through_output(f);
                        nw_framer_mark_ready(f);
                        return 0;
                    });
                    nw_framer_write_output(framer, request.bytes, request.length);
                    return nw_framer_start_result_will_mark_ready;
                });
            nw_protocol_stack_t stack = nw_parameters_copy_default_protocol_stack(params);
            nw_protocol_stack_prepend_application_protocol(stack, nw_framer_create_options(definition));
        }
        nw_connection_t conn = nw_connection_create(endpoint, params);
        if (!conn) { *ready = -EIO; return NULL; }
        int ends[2];
        if (pipe(ends) < 0) { *ready = -errno; return NULL; }
        int reader = pipe_reader(ends);
        if (reader < 0) {
            *ready = -errno;
            close(ends[0]);
            close(ends[1]);
            return NULL;
        }
        BhopTlsStream *wire = [BhopTlsStream new];
        if (pthread_mutex_init(&wire->lock, NULL) != 0) abort();
        wire->input = ends[0];
        wire->notify = ends[1];
        wire->queue = queue;
        wire->conn = conn;
        nw_connection_set_queue(conn, queue);
        __weak BhopTlsStream *weak = wire;
        __block bool connected = false;
        nw_connection_set_state_changed_handler(conn, ^(nw_connection_state_t state, nw_error_t error) {
            BhopTlsStream *strong = weak;
            if (!strong || strong->stopping) return;
            if (state == nw_connection_state_ready && !connected) {
                connected = true;
                nw_protocol_metadata_t info = nw_connection_copy_protocol_metadata(strong->conn, nw_protocol_copy_tls_definition());
                sec_protocol_metadata_t metadata = info ? nw_tls_copy_sec_protocol_metadata(info) : nil;
                const char *selected = NULL;
                const char *owned = NULL;
                if (metadata) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150500
                    if (@available(macOS 15.5, *)) {
                        owned = sec_protocol_metadata_copy_negotiated_protocol(metadata);
                        selected = owned;
                    } else
#endif
                    {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                        selected = sec_protocol_metadata_get_negotiated_protocol(metadata);
#pragma clang diagnostic pop
                    }
                }
                bool valid = metadata && (selected ? strcmp(selected, protocol.UTF8String) == 0 : !required);
                free((void *)owned);
                [strong finish:valid ? 0 : -EPROTO data:nil];
            } else if (state == nw_connection_state_failed || state == nw_connection_state_cancelled ||
                       (!connected && state == nw_connection_state_waiting && error &&
                        nw_error_get_error_domain(error) == nw_error_domain_tls)) {
                strong->terminal = socket_error(error);
                // Once connected, the operation callback owns completion. A
                // state callback must not consume a pending receive's data.
                if (!connected) [strong finish:strong->terminal data:nil];
            }
        });
        *ready = reader;
        return (__bridge_retained void *)wire;
    }
}

int bhop_tls_step(void *handle, int op, uint8_t *dst, const uint8_t *src, size_t len)
{
    @autoreleasepool {
        BhopTlsStream *wire = (__bridge BhopTlsStream *)handle;
        if (!wire->pending) {
            if (op != BHOP_TLS_HANDSHAKE && (!len || len > BHOP_TLS_CHUNK)) return -EINVAL;
            NSData *bytes = src ? [NSData dataWithBytes:src length:len] : nil;
            wire->pending = true;
            dispatch_async(wire->queue, ^{
                wire->active = true;
                if (wire->terminal) {
                    int error = wire->terminal < 0 ? wire->terminal : (op == BHOP_TLS_READ ? 0 : -EPIPE);
                    [wire finish:error data:nil];
                } else if (op == BHOP_TLS_HANDSHAKE) {
                    nw_connection_start(wire->conn);
                } else if (op == BHOP_TLS_READ) {
                    [wire receive:(uint32_t)len];
                } else {
                    dispatch_data_t data = dispatch_data_create(bytes.bytes, len, wire->queue, ^{ (void)bytes; });
                    nw_connection_send(wire->conn, data, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true,
                        ^(nw_error_t error) { [wire finish:error ? socket_error(error) : (int)len data:nil]; });
                }
            });
        }
        pthread_mutex_lock(&wire->lock);
        if (!wire->complete) {
            pthread_mutex_unlock(&wire->lock);
            return BHOP_TLS_WANT_READ;
        }
        char token;
        ssize_t n;
        do { n = read(wire->input, &token, 1); } while (n < 0 && errno == EINTR);
        if (n != 1) abort();
        int result = wire->result;
        dispatch_data_t payload = wire->payload;
        wire->payload = nil;
        wire->complete = false;
        wire->pending = false;
        pthread_mutex_unlock(&wire->lock);
        if (payload && result > 0) {
            const void *bytes;
            size_t size;
            dispatch_data_t mapped __attribute__((objc_precise_lifetime)) =
                dispatch_data_create_map(payload, &bytes, &size);
            if (!mapped || size > len || size != (size_t)result) return -EIO;
            memcpy(dst, bytes, size);
        }
        return result;
    }
}

void bhop_tls_close(void *handle)
{
    BhopTlsStream *wire = (__bridge_transfer BhopTlsStream *)handle;
    dispatch_async(wire->queue, ^{
        wire->stopping = true;
        nw_connection_cancel(wire->conn);
    });
}