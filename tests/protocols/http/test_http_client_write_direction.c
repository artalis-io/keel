/* Public fresh-connect contract test. The scripted TLS engine needs real
 * transport input before accepting one write; it never implements cryptography. */
#include "utest.h"
#include <keel/keel.h>
#include "net_compat.h"
#include "platform_socket.h"
#include "socket.h"
#include "http_client_internal.h"
#include "event_ctx_internal.h"
#ifdef KL_WRITE_DIRECTION_OBSERVER
#include "tls_io_observer.h"
#endif
#include <stdio.h>
#include <string.h>

typedef struct WdCtx WdCtx;
typedef struct { KlTls base; WdCtx *ctx; KlAllocator alloc; const KlSocketProvider *sp; int bound, authenticated, failed; size_t off; int response; } WdTls;
struct WdCtx {
    KlHttpClient *client; WdTls *tls;
    int target, need, controls, unlocked, writes, zeroes, reads, h_records;
    int factories, bindings, hostname, destroyed, shutdowns, wrong_retry, bad_read, callbacks, status, error, body_calls;
    int live;
    KlAllocator inner;
    const void *blocked; size_t blocked_len;
    unsigned borrowed_checksum;
    char expected[8192], accepted[8192], received[8192];
    size_t expected_len, accepted_len, received_len;
};
static void *wd_malloc(void *ctx,size_t n) { WdCtx *p=ctx; void *m=kl_malloc(&p->inner,n); if(m)++p->live; return m; }
static void *wd_realloc(void *ctx,void *m,size_t old,size_t n) { WdCtx *p=ctx; void *q=kl_realloc(&p->inner,m,old,n); if(!m&&q)++p->live; return q; }
static void wd_free(void *ctx,void *m,size_t n) { WdCtx *p=ctx; if(m)--p->live; kl_free(&p->inner,m,n); }
static KlTlsResult wd_handshake(KlTls *self,KlSocketHandle fd) { WdTls *t=(WdTls *)self; (void)fd; if(!t->bound||!t->ctx->hostname)return KL_TLS_ERROR; t->authenticated=1; return KL_TLS_OK; }
static void wd_bind(KlTls *self,const KlSocketProvider *sp) { WdTls *t=(WdTls *)self; if(t->authenticated&&t->sp!=sp){++t->ctx->wrong_retry;return;} t->bound=1;t->sp=sp;++t->ctx->bindings; }
static int wd_hostname(KlTls *self,const char *name) { WdTls *t=(WdTls *)self; if(strcmp(name,"127.0.0.1"))return -1; ++t->ctx->hostname;return 0; }
static kl_ssize_t wd_fail(WdTls *t) { t->failed=1;return -1; }
static const char wd_response[]="HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
static kl_ssize_t wd_read(KlTls *self,KlSocketHandle fd,void *buf,size_t len) {
    WdTls *t=(WdTls *)self;WdCtx *p=t->ctx;++p->reads;
    if(t->failed)return -1;
    if(p->blocked){++p->bad_read;return wd_fail(t);}
    if(!t->response){char ch;kl_ssize_t n=kl_sock_recv(t->sp,fd,&ch,1);if(n<0){if(kl_sock_io_status(t->sp)==KL_IO_WOULD_BLOCK)return 0;return wd_fail(t);}if(n!=1||ch!='H')return wd_fail(t);t->response=1;++p->h_records;}
    size_t n=sizeof(wd_response)-1-t->off;if(n>len)n=len;
    if(n){memcpy(buf,wd_response+t->off,n);t->off+=n;}
    return (kl_ssize_t)n;
}
static kl_ssize_t wd_write(KlTls *self,KlSocketHandle fd,const void *buf,size_t len) {
    WdTls *t=(WdTls *)self;WdCtx *p=t->ctx;++p->writes;
    if(t->failed)return -1;
    if(!p->client)return wd_fail(t);
    int phase=p->client->state==KL_HTTP_CLIENT_SENDING?0:p->client->chunk_phase;
    if(!p->expected_len){
        size_t n=p->client->request_len;const char tail[]="7\r\npayload\r\n0\r\n\r\n";
        size_t extra=p->client->body_read?sizeof(tail)-1:0;
        if(n>sizeof(p->expected)-extra)return wd_fail(t);
        memcpy(p->expected,p->client->request_buf,n);if(extra)memcpy(p->expected+n,tail,extra);p->expected_len=n+extra;
    }
    if(phase==p->target&&!p->unlocked){
        if(!p->blocked){p->blocked=buf;p->blocked_len=len;}
        else if(p->blocked!=buf||p->blocked_len!=len)++p->wrong_retry;
        while(p->controls<p->need){
            char ch;kl_ssize_t n=kl_sock_recv(t->sp,fd,&ch,1);
            if(n<0){if(kl_sock_io_status(t->sp)==KL_IO_WOULD_BLOCK){++p->zeroes;return 0;}return wd_fail(t);}
            if(n!=1||ch!='R')return wd_fail(t);
            ++p->controls;
        }
        p->unlocked=1;p->blocked=NULL;p->blocked_len=0;
    }
    /* Real partial transport acceptance, never pretend a buffered write sent. */
    size_t n=len>3?3:len;kl_ssize_t w=kl_sock_send(t->sp,fd,buf,n);
    if(w<0){if(kl_sock_io_status(t->sp)==KL_IO_WOULD_BLOCK)return 0;return wd_fail(t);}
    if(w>0){if((size_t)w>sizeof(p->accepted)-p->accepted_len)return wd_fail(t);memcpy(p->accepted+p->accepted_len,buf,(size_t)w);p->accepted_len+=(size_t)w;}
    return w;
}
static size_t wd_pending(KlTls *self) { WdTls *t=(WdTls *)self; return !t->failed&&t->response?sizeof(wd_response)-1-t->off:0; }
static KlTlsResult wd_shutdown(KlTls *self,KlSocketHandle fd) { WdTls *t=(WdTls *)self;(void)fd;++t->ctx->shutdowns;return t->failed||t->ctx->blocked?KL_TLS_ERROR:KL_TLS_OK; }
static void wd_reset(KlTls *self) { WdTls *t=(WdTls *)self;t->off=0;t->response=0;t->authenticated=0;t->failed=0;t->ctx->controls=0;t->ctx->unlocked=0;t->ctx->blocked=NULL;t->ctx->blocked_len=0; }
static void wd_destroy(KlTls *self) {
    WdTls *t=(WdTls *)self;WdCtx *p=t->ctx;
    if(p->blocked)for(size_t i=0;i<p->blocked_len;i++)p->borrowed_checksum+=((const volatile unsigned char *)p->blocked)[i];
    ++p->destroyed;p->tls=NULL;KlAllocator a=t->alloc;kl_free(&a,t,sizeof(*t));
}
static KlTls *wd_factory(KlTlsCtx *ctx,KlAllocator *a) {
    WdCtx *p=(WdCtx *)ctx;WdTls *t=kl_malloc(a,sizeof(*t));if(!t)return NULL;memset(t,0,sizeof(*t));t->ctx=p;t->alloc=*a;p->tls=t;++p->factories;
    t->base=(KlTls){.handshake=wd_handshake,.read=wd_read,.write=wd_write,.shutdown=wd_shutdown,.pending=wd_pending,.reset=wd_reset,.destroy=wd_destroy,.set_hostname=wd_hostname,.set_socket_provider=wd_bind};return &t->base;
}
static void wd_done(KlHttpClient *c,void *ctx) { WdCtx *p=ctx;++p->callbacks;p->error=kl_http_client_last_error(c);const KlHttpClientResponse *r=kl_http_client_response(c);p->status=r?r->status:0; }
static kl_ssize_t wd_body(char *buf,size_t cap,void *ctx) { WdCtx *p=ctx;if(p->body_calls++)return 0;if(cap<7)return -1;memcpy(buf,"payload",7);return 7; }
static void wd_drain(WdCtx *p,KlSocketHandle fd) { if(!kl_handle_valid(fd))return;for(;;){char b[256];kl_ssize_t n=kl_sockdef_recv(fd,b,sizeof(b));if(n<=0)return;if((size_t)n>sizeof(p->received)-p->received_len)return;memcpy(p->received+p->received_len,b,(size_t)n);p->received_len+=(size_t)n;} }
typedef struct {KlEventCtx *ev;int calls;} WdFair;
static void wd_fair(KlSocketHandle fd,KlEventMask ready,void *ctx) {WdFair *f=ctx;char b;if((ready&KL_EVENT_READ)&&kl_sockdef_recv(fd,&b,1)==1&&b=='F')++f->calls;kl_watcher_del(f->ev,fd);}
static void wd_exercise(int *utest_result,int stream,int target,int need,int ending) {
    WdCtx p={.target=target,.need=need,.inner=kl_allocator_default()};KlAllocator a={wd_malloc,wd_realloc,wd_free,&p};KlEventCtx ev;
    ASSERT_EQ(kl_internal_plat_socket_runtime_init(),0);ASSERT_EQ(kl_event_ctx_init(&ev,&a),0);
    KlSocketHandle listener=KL_INVALID_SOCKET,peer=KL_INVALID_SOCKET;int fair[2]={-1,-1};KlHttpClient *client=NULL;
    listener=(KlSocketHandle)socket(AF_INET,SOCK_STREAM,0);EXPECT_TRUE(kl_handle_valid(listener));if(!kl_handle_valid(listener))goto cleanup;
    struct sockaddr_in addr;memset(&addr,0,sizeof(addr));addr.sin_family=AF_INET;addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    EXPECT_EQ(bind(listener,(struct sockaddr *)&addr,sizeof(addr)),0);EXPECT_EQ(listen(listener,1),0);EXPECT_EQ(kl_test_set_nonblock(listener),0);
    socklen_t alen=sizeof(addr);EXPECT_EQ(getsockname(listener,(struct sockaddr *)&addr,&alen),0);
    char url[96];snprintf(url,sizeof(url),"https://127.0.0.1:%d/",(int)ntohs(addr.sin_port));
    KlTlsConfig tls={.ctx=(KlTlsCtx *)&p,.factory=wd_factory};KlHttpClientConfig cfg={.tls=&tls,.timeout_ms=ending==1?30:200};
    KlHttpClientStreamCfg body={.body_read=wd_body,.user_data=&p};
    client=kl_http_client_start_s(&ev,&a,&cfg,"POST",url,NULL,0,stream?NULL:"hello?",stream?0:6,stream?&body:NULL,wd_done,&p);EXPECT_TRUE(client!=NULL);if(!client)goto cleanup;p.client=client;
    for(int i=0;i<100&&!p.zeroes&&!p.callbacks;i++){
        EXPECT_GE(kl_event_ctx_run(&ev,16,0),0);
        if(!kl_handle_valid(peer)){peer=(KlSocketHandle)accept(listener,NULL,NULL);if(kl_handle_valid(peer))EXPECT_EQ(kl_test_set_nonblock(peer),0);}
        wd_drain(&p,peer);
    }
    EXPECT_TRUE(p.zeroes>0);EXPECT_TRUE(kl_handle_valid(peer));if(!p.zeroes||!kl_handle_valid(peer))goto cleanup;
    EXPECT_EQ(kl_test_socketpair(fair),0);WdFair other={&ev,0};EXPECT_EQ(kl_test_set_nonblock(fair[0]),0);EXPECT_EQ(kl_watcher_add(&ev,fair[0],KL_EVENT_READ,wd_fair,&other),0);EXPECT_EQ(kl_sockdef_send(fair[1],"F",1),(kl_ssize_t)1);
    for(int round=0;round<need;round++){
        int before=p.writes;KlWatcher *watch=ev.watchers;while(watch&&watch->fd!=client->fd)watch=watch->next;
#ifdef KL_WRITE_DIRECTION_OBSERVER
        unsigned observed=(unsigned)kl_internal_tls_observer_want(client->tls);
#else
        unsigned observed=0;
#endif
        fprintf(stderr,"WRITE_WAIT stream=%d phase=%d round=%d writes=%d zeros=%d observed=%u registered=%u\n",stream,target,round,p.writes,p.zeroes,observed,watch?(unsigned)watch->mask:0);
        EXPECT_TRUE(watch&&watch->mask==KL_EVENT_READ);
        EXPECT_GE(kl_event_ctx_run(&ev,16,0),0);EXPECT_GE(kl_event_ctx_run(&ev,16,0),0);
        EXPECT_EQ(p.writes,before);EXPECT_EQ(p.wrong_retry,0);
        if(ending)break;
        const char *input=round+1==need?"RH":"R";size_t n=round+1==need?2:1;
        EXPECT_EQ(kl_sockdef_send(peer,input,n),(kl_ssize_t)n);
        if(round+1<need)for(int i=0;i<100&&p.controls<=round;i++){EXPECT_GE(kl_event_ctx_run(&ev,16,0),0);wd_drain(&p,peer);}
    }
    EXPECT_EQ(other.calls,1);
    if(ending==2){int before=p.writes;kl_http_client_cancel(client);for(int i=0;i<3;i++)EXPECT_GE(kl_event_ctx_run(&ev,16,0),0);EXPECT_EQ(p.writes,before);EXPECT_EQ(p.callbacks,0);}
    else {uint64_t end=kl_monotonic_ms()+500;while(!p.callbacks&&kl_monotonic_ms()<end){EXPECT_GE(kl_event_ctx_run(&ev,16,5),0);wd_drain(&p,peer);}EXPECT_EQ(p.callbacks,1);if(ending==1){EXPECT_EQ(p.error,KL_ERR_TIMEOUT);EXPECT_EQ(p.accepted_len,(size_t)0);}else{
        /* A successful send means accepted by TCP, not already received by the
         * independent peer. Drain the finite tail through actual readiness. */
        while(p.received_len<p.expected_len&&kl_monotonic_ms()<end){
            if(kl_test_poll1(peer,0,5)<0)break;
            wd_drain(&p,peer);
        }
        EXPECT_EQ(p.error,KL_ERR_NONE);EXPECT_EQ(p.status,200);EXPECT_EQ(p.controls,need);EXPECT_EQ(p.h_records,1);EXPECT_EQ(p.accepted_len,p.expected_len);EXPECT_EQ(p.received_len,p.expected_len);EXPECT_EQ(memcmp(p.accepted,p.expected,p.expected_len),0);EXPECT_EQ(memcmp(p.received,p.expected,p.expected_len),0);if(stream)EXPECT_EQ(p.body_calls,2);}}
cleanup:
    if(client)kl_http_client_free(client);
    if(fair[0]>=0){kl_watcher_del(&ev,fair[0]);kl_test_closesock(fair[0]);}if(fair[1]>=0)kl_test_closesock(fair[1]);
    if(kl_handle_valid(peer))kl_test_closesock(peer);
    if(kl_handle_valid(listener))kl_test_closesock(listener);
    kl_event_ctx_free(&ev);
    EXPECT_EQ(p.destroyed,p.factories);EXPECT_EQ(p.bad_read,0);EXPECT_EQ(p.wrong_retry,0);EXPECT_EQ(p.live,0);
    if(ending)EXPECT_TRUE(p.borrowed_checksum>0);
    fprintf(stderr,"WRITE_RESULT stream=%d phase=%d need=%d ending=%d writes=%d zeros=%d control=%d callbacks=%d error=%d status=%d live=%d\n",stream,target,need,ending,p.writes,p.zeroes,p.controls,p.callbacks,p.error,p.status,p.live);
}
UTEST(write_direction, normal_request_waits_for_read) {wd_exercise(utest_result,0,0,1,0);}
UTEST(write_direction, streaming_request_head_waits_for_read) {wd_exercise(utest_result,1,0,1,0);}
UTEST(write_direction, chunk_size_waits_for_read) {wd_exercise(utest_result,1,1,1,0);}
UTEST(write_direction, chunk_payload_waits_for_read) {wd_exercise(utest_result,1,2,1,0);}
UTEST(write_direction, chunk_trailer_waits_for_read) {wd_exercise(utest_result,1,3,1,0);}
UTEST(write_direction, final_chunk_waits_for_read) {wd_exercise(utest_result,1,4,1,0);}
UTEST(write_direction, repeated_read_dependencies_preserve_arguments) {wd_exercise(utest_result,0,0,2,0);}
UTEST(write_direction, deadline_stops_pending_read_dependent_write) {wd_exercise(utest_result,0,0,1,1);}
UTEST(write_direction, cancellation_stops_pending_read_dependent_write) {wd_exercise(utest_result,0,0,1,2);}
UTEST_MAIN();
