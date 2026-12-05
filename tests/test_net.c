/* LAN networking contracts (EXMBO_LAN=1): only the local network is reachable, in both
 * directions. The checks run against this machine's real sockets on loopback. */
#undef NDEBUG /* the checks are asserts; release builds define NDEBUG */
#include "../src/runtime_net.c"
#include <assert.h>

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) { (void)table; (void)count; (void)nid; return 0; }
int32_t runtime_guest_errno(int e) { return e; }

static struct sockaddr_in at(const char *ip, unsigned port) {
    struct sockaddr_in a={0};
    a.sin_family=AF_INET; a.sin_port=htons((uint16_t)port);
    assert(inet_pton(AF_INET,ip,&a.sin_addr)==1);
    return a;
}
static GuestSockaddrIn guest(const char *ip, unsigned port) {
    struct sockaddr_in a=at(ip,port);
    GuestSockaddrIn g={sizeof(GuestSockaddrIn),2,a.sin_port,a.sin_addr.s_addr,0,{0}};
    return g;
}
static int allowed(const char *ip) { struct sockaddr_in a=at(ip,3074); return refused(&a)==NULL; }

/* `test_net peers <self-ip> <count> <peer>...`: the configured set is resolved from the environment
 * at the first fan-out, so each case needs its own process. */
static int peers_mode(int argc, char **argv) {
    if (argc < 4) { printf("usage: %s peers <self> <count> [peer...]\n", argv[0]); return 2; }
    lan_address(); /* resolve the interface first; setting lan_ip before this would be overwritten */
    assert(inet_pton(AF_INET,argv[2],&lan_ip)==1);
    inet_pton(AF_INET,"255.0.0.0",&lan_mask);
    uint32_t targets[LOOPBACK_PEERS_MAX+1]; size_t n=0;
    loopback_peer_targets(targets,&n);
    unsigned want=(unsigned)strtoul(argv[3],NULL,10);
    if (n!=want) { printf("peers: %zu targets, want %u\n",n,want); return 3; }
    struct in_addr self; assert(inet_pton(AF_INET,argv[2],&self)==1);
    if (targets[0]!=self.s_addr) { puts("peers: self is not the first target"); return 4; }
    for (int i=4;i<argc;++i) {
        struct in_addr p; assert(inet_pton(AF_INET,argv[i],&p)==1);
        int found=0;
        for (size_t j=0;j<n;++j) if (targets[j]==p.s_addr) { found=1; break; }
        if (!found) { printf("peers: %s missing\n",argv[i]); return 5; }
    }
    /* Delivery: self always gets its own copy; a listed peer gets one; an unlisted peer gets none.
     * The cases use the default set too, so pick the addresses from the resolved set. */
    struct in_addr listed={0}, unlisted={0};
    for (size_t j=1;j<n;++j) if (targets[j]!=self.s_addr) { listed.s_addr=targets[j]; break; }
    for (unsigned i=1;i<=16 && !unlisted.s_addr;++i) {
        uint32_t cand=htonl(0x7f000000u|i), in=0;
        for (size_t j=0;j<n;++j) if (targets[j]==cand) { in=1; break; }
        if (!in) unlisted.s_addr=cand;
    }
    if (listed.s_addr && unlisted.s_addr) {
        char lip[32], uip[32], sip[32];
        inet_ntop(AF_INET,&listed,lip,sizeof lip);
        inet_ntop(AF_INET,&unlisted,uip,sizeof uip);
        inet_ntop(AF_INET,&self,sip,sizeof sip);
        int rx=net_socket("peers-rx",2,2,0); assert(rx>=0);
        GuestSockaddrIn g=guest(lip,0); assert(net_bind(rx,&g,sizeof(g))==0);
        struct sockaddr_in bound; socklen_t bn=sizeof(bound);
        assert(getsockname(rx,(struct sockaddr *)&bound,&bn)==0);
        unsigned port=ntohs(bound.sin_port);
        int ru=net_socket("peers-rx1",2,2,0); assert(ru>=0);
        GuestSockaddrIn gu=guest(uip,port); assert(net_bind(ru,&gu,sizeof(gu))==0);
        int tx=net_socket("peers-tx",2,2,0); assert(tx>=0);
        GuestSockaddrIn own=guest(sip,port); assert(net_bind(tx,&own,sizeof(own))==0);
        GuestSockaddrIn dest=guest(sip,port);
        assert(net_sendto(tx,"p",1,0,&dest,sizeof(dest))==1);
        char b[4];
        int self_copy=recv(tx,b,sizeof(b),MSG_DONTWAIT);
        int peer_copy=recv(rx,b,sizeof(b),MSG_DONTWAIT);
        int unlisted_copy=recv(ru,b,sizeof(b),MSG_DONTWAIT);
        net_close(rx); net_close(ru); net_close(tx);
        if (self_copy!=1 || peer_copy!=1 || unlisted_copy>=0) {
            printf("peers delivery: self=%d listed(%s)=%d unlisted(%s)=%d\n",
                   self_copy,lip,peer_copy,uip,unlisted_copy);
            return 6;
        }
    }
    puts("net peers test: ok");
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1],"peers")) return peers_mode(argc,argv);
    /* The console's LAN: 192.168.4.10 on a /22 (broadcast 192.168.7.255). */
    lan_address();
    inet_pton(AF_INET,"192.168.4.10",&lan_ip);
    inet_pton(AF_INET,"255.255.252.0",&lan_mask);

    /* Local destinations: loopback, the private ranges, link-local, the VPN range, broadcast. */
    const char *local[]={"127.0.0.1","127.0.0.3","10.0.0.1","10.255.255.255","172.16.0.1","172.31.255.254",
                         "192.168.0.1","192.168.4.1","169.254.10.20","100.64.0.1","100.127.255.254",
                         "255.255.255.255","192.168.7.255"};
    for (size_t i=0;i<sizeof(local)/sizeof(*local);++i) { if (!allowed(local[i])) printf("not allowed: %s\n",local[i]); assert(allowed(local[i])); }
    /* Internet addresses, including the edges just outside each local range. */
    const char *internet[]={"8.8.8.8","1.1.1.1","203.0.113.10","172.15.255.255","172.32.0.1",
                            "192.169.0.1","169.253.255.255","100.63.255.255","100.128.0.1","11.0.0.1",
                            "126.255.255.255","128.0.0.1"};
    for (size_t i=0;i<sizeof(internet)/sizeof(*internet);++i) {
        struct sockaddr_in a=at(internet[i],3074);
        if (allowed(internet[i])) printf("allowed: %s\n",internet[i]);
        assert(!strcmp(refused(&a),"not on the local network"));
    }
    { struct sockaddr_in a=at("224.0.0.251",5353); assert(!strcmp(refused(&a),"multicast")); }
    { struct sockaddr_in a=at("239.255.255.250",1900); assert(!strcmp(refused(&a),"UPnP")); }
    { struct sockaddr_in a=at("192.168.4.1",1900); assert(!strcmp(refused(&a),"UPnP")); } /* even the router */

    /* sendto: an internet address never reaches the host socket; a local one does. */
    int32_t udp=net_socket("test",2,2,0);
    assert(udp>=0);
    GuestSockaddrIn loop_any=guest("127.0.0.1",0);
    assert(net_bind(udp,&loop_any,sizeof(loop_any))==0);
    GuestSockaddrIn far=guest("8.8.8.8",3074);
    assert(net_sendto(udp,"x",1,0,&far,sizeof(far))==NET_ERROR(G_ENETUNREACH));
    assert(*net_errno_loc()==G_ENETUNREACH);
    struct sockaddr_in self; socklen_t n=sizeof(self);
    assert(getsockname(udp,(struct sockaddr *)&self,&n)==0);
    GuestSockaddrIn back={sizeof(GuestSockaddrIn),2,self.sin_port,self.sin_addr.s_addr,0,{0}};
    assert(net_sendto(udp,"y",1,0,&back,sizeof(back))==1);
    char byte=0;
    assert(recv(udp,&byte,1,0)==1 && byte=='y'); /* only the local packet arrived */
    /* connect: refused the same way. */
    assert(net_connect(udp,&far,sizeof(far))==NET_ERROR(G_ENETUNREACH));
    assert(net_close(udp)==0);

    /* accept: a connection from the local network is accepted. */
    int32_t listener=net_socket("listen",2,1,0);
    assert(listener>=0);
    assert(net_bind(listener,&loop_any,sizeof(loop_any))==0);
    assert(net_listen(listener,4)==0);
    n=sizeof(self);
    assert(getsockname(listener,(struct sockaddr *)&self,&n)==0);
    int client=socket(AF_INET,SOCK_STREAM,0);
    assert(connect(client,(struct sockaddr *)&self,sizeof(self))==0);
    GuestSockaddrIn peer; uint32_t peer_size=sizeof(peer);
    int32_t accepted=net_accept(listener,&peer,&peer_size);
    assert(accepted>=0 && peer.family==2 && peer.addr==htonl(INADDR_LOOPBACK));
    close(client); net_close(accepted); net_close(listener);

    /* Loopback test mode: a packet sent to the instance's own reported LAN address is also
     * delivered to the other 127.0.0.x instances (MAXIBOOST ON's VSTG socket does this). */
    inet_pton(AF_INET,"127.0.0.2",&lan_ip);
    inet_pton(AF_INET,"255.0.0.0",&lan_mask);
    int32_t receiver=net_socket("fanout-rx",2,2,0);
    assert(receiver>=0);
    GuestSockaddrIn rx=guest("127.0.0.3",0);
    assert(net_bind(receiver,&rx,sizeof(rx))==0);
    n=sizeof(self);
    assert(getsockname(receiver,(struct sockaddr *)&self,&n)==0);
    int32_t fan=net_socket("fanout-tx",2,2,0);
    assert(fan>=0);
    GuestSockaddrIn own={sizeof(GuestSockaddrIn),2,self.sin_port,0,0,{0}};
    assert(inet_pton(AF_INET,"127.0.0.2",&own.addr)==1);
    assert(net_bind(fan,&own,sizeof(own))==0);
    GuestSockaddrIn dest={sizeof(GuestSockaddrIn),2,self.sin_port,0,0,{0}};
    assert(inet_pton(AF_INET,"127.0.0.2",&dest.addr)==1);
    assert(net_sendto(fan,"fan",3,0,&dest,sizeof(dest))==3);
    char fan_msg[8]={0};
    assert(recv(receiver,fan_msg,sizeof(fan_msg),MSG_DONTWAIT)==3);
    assert(!memcmp(fan_msg,"fan",3));
    /* The sender's own address is a target too: exactly one self copy (the normal send is skipped
     * in the fan-out branch, so this must not be two). */
    char self_msg[8]={0};
    assert(recv(fan,self_msg,sizeof(self_msg),MSG_DONTWAIT)==3);
    assert(!memcmp(self_msg,"fan",3));
    assert(recv(fan,self_msg,sizeof(self_msg),MSG_DONTWAIT)<0);
    net_close(receiver); net_close(fan);

    /* Any 127.x address works, not just .2..9: an instance on .10 receives its own packet and a
     * peer on .1 receives a copy. The peer set was already resolved (default .1..16). */
    int32_t rx1=net_socket("fanout-rx1",2,2,0);
    assert(rx1>=0);
    GuestSockaddrIn a1=guest("127.0.0.1",0);
    assert(net_bind(rx1,&a1,sizeof(a1))==0);
    n=sizeof(self);
    assert(getsockname(rx1,(struct sockaddr *)&self,&n)==0);
    int32_t tx10=net_socket("fanout-tx10",2,2,0);
    assert(tx10>=0);
    GuestSockaddrIn a10={sizeof(GuestSockaddrIn),2,self.sin_port,0,0,{0}};
    assert(inet_pton(AF_INET,"127.0.0.10",&a10.addr)==1);
    assert(net_bind(tx10,&a10,sizeof(a10))==0);
    inet_pton(AF_INET,"127.0.0.10",&lan_ip);
    assert(net_sendto(tx10,"ten",3,0,&a10,sizeof(a10))==3);
    char ten[8]={0};
    assert(recv(tx10,ten,sizeof(ten),MSG_DONTWAIT)==3);
    assert(!memcmp(ten,"ten",3));
    assert(recv(rx1,ten,sizeof(ten),MSG_DONTWAIT)==3);
    assert(!memcmp(ten,"ten",3));
    /* A limited broadcast is delivered to the whole test set, including self. */
    GuestSockaddrIn bc=a10;
    bc.addr=htonl(INADDR_BROADCAST);
    assert(net_sendto(tx10,"bc",2,0,&bc,sizeof(bc))==2);
    char b1[8]={0}, b10[8]={0};
    assert(recv(rx1,b1,sizeof(b1),MSG_DONTWAIT)==2);
    assert(!memcmp(b1,"bc",2));
    assert(recv(tx10,b10,sizeof(b10),MSG_DONTWAIT)==2);
    assert(!memcmp(b10,"bc",2));
    net_close(rx1); net_close(tx10);

    puts("net test: ok");
    return 0;
}
