// SPDX-License-Identifier: GPL-2.0
/* Only for the diskless test guest. Include the candidate unchanged, replacing
 * the controller calls with in-memory rings. Nothing is registered on the bus.
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <asm/hypervisor.h>
#include <linux/thunderbolt.h>
#include <linux/etherdevice.h>
#include <net/page_pool/helpers.h>
#include <net/tcp.h>
#include <net/gso.h>

static struct device *dma_dev_test;
static struct ring_frame *completion;
static struct sk_buff *received;
static int alloc_until_failure = -1;
static int enqueue_status;
static int posted;

static struct page *allocate_test_page(struct page_pool *pool)
{
	if (alloc_until_failure == 0)
		return NULL;
	if (alloc_until_failure > 0)
		alloc_until_failure--;
	return page_pool_dev_alloc_pages(pool);
}

#pragma push_macro("module_init")
#pragma push_macro("module_exit")
#undef module_init
#undef module_exit
#define module_init(fn) static_assert(__same_type(&fn, (int (*)(void))NULL))
#define module_exit(fn) static_assert(__same_type(&fn, (void (*)(void))NULL))
#define tb_ring_dma_device(r) dma_dev_test
#define tb_ring_rx(r, f) enqueue_status
#define tb_ring_tx(r, f) do { posted++; } while (0)
#define tb_ring_poll(r) completion
#define tb_ring_poll_complete(r) do { } while (0)
#define tb_ring_start(r) do { (r)->running = true; } while (0)
#define tb_ring_stop(r) do { (r)->running = false; } while (0)
#define tb_xdomain_alloc_in_hopid(x, h) (h)
#define tb_xdomain_release_in_hopid(x, h) do { } while (0)
#define tb_xdomain_enable_paths(...) 0
#define page_pool_dev_alloc_pages(p) allocate_test_page(p)
#define napi_gro_receive(n, packet) do { received = (packet); } while (0)
#include "main.c"
#pragma pop_macro("module_init")
#pragma pop_macro("module_exit")

static void supply(struct tbnet *net, int idx, int count, int size)
{
	struct tbnet_ring *r = &net->rx_ring;
	struct tbnet_frame *t = &r->frames[r->cons % TBNET_RING_SIZE];
	struct thunderbolt_ip_frame_header *h = page_address(t->page);
	u8 *body = (u8 *)(h + 1);

	h->frame_count = cpu_to_le32(count);
	h->frame_id = cpu_to_le16(19);
	h->frame_size = cpu_to_le32(size);
	h->frame_index = cpu_to_le16(idx);
	memset(body, 0x10 + idx, size);
	if (!idx) {
		struct ethhdr *eth = (void *)body;

		eth->h_proto = htons(ETH_P_IP);
	}
	t->frame.size = (size + sizeof(*h)) % TBNET_FRAME_SIZE;
	completion = &t->frame;
	local_bh_disable();
	tbnet_poll(&net->napi, 1);
	local_bh_enable();
}

#define CHECK(cond) do { if (!(cond)) { pr_err("POOL_FAIL line %d\n", __LINE__); goto out; } } while (0)
/* Exercise real Linux feature selection and segmentation, then reconstruct
 * the large direct datagram from the actual driver transmit buffers.
 */
static int __init check_direct(struct tbnet *net)
{
	static const struct tb_service svc = { .prtcstns = TBNET_MATCH_FRAGS_ID };
	static const u8 mac[] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x0b };
	struct net_device *dev = net->dev;
	struct sk_buff *skb = NULL, *list = NULL, *s;
	struct ethhdr *eth;
	struct iphdr *ip;
	struct tcphdr *tcp;
	unsigned int off = 0, i, n, mss = 8102, payload = 8 * mss;
	u8 *wire = kzalloc(SZ_64K, GFP_KERNEL);
	int ret = -EINVAL;

	CHECK(wire);
	net->svc = &svc;
	dev->netdev_ops = &tbnet_netdev_ops;
	dev->features = NETIF_F_IP_CSUM | NETIF_F_SG | NETIF_F_TSO;
	dev->mtu = 9000;
	/* Set GSO limits explicitly on this unregistered device. */
	dev->gso_max_segs = 65535;
	dev->gso_max_size = 65536;
	dev->gso_ipv4_max_size = 65536;
	skb = alloc_skb(512, GFP_KERNEL);
	CHECK(skb);
	skb->dev = dev;
	skb_reserve(skb, 64);
	skb_reset_mac_header(skb);
	eth = skb_put_zero(skb, ETH_HLEN);
	ether_addr_copy(eth->h_dest, mac);
	eth->h_proto = skb->protocol = htons(ETH_P_IP);
	skb_set_network_header(skb, ETH_HLEN);
	ip = skb_put_zero(skb, sizeof(*ip));
	ip->version = 4;
	ip->ihl = 5;
	ip->protocol = IPPROTO_TCP;
	ip->saddr = htonl(0xc000020a);
	ip->daddr = htonl(0xc000020b);
	ip->ttl = 64;
	ip->frag_off = htons(IP_DF);
	ip->tot_len = htons(40 + payload);
	ip_send_check(ip);
	skb_set_transport_header(skb, ETH_HLEN + sizeof(*ip));
	tcp = skb_put_zero(skb, sizeof(*tcp));
	tcp->doff = 5;
	tcp->ack = 1;
	tcp->source = htons(5217);
	tcp->dest = htons(40004);
	tcp->check = ~tcp_v4_check(20 + payload, ip->saddr, ip->daddr, 0);
	skb->ip_summed = CHECKSUM_PARTIAL;
	skb->csum_start = skb_transport_header(skb) - skb->head;
	skb->csum_offset = offsetof(struct tcphdr, check);
	for (i = 0; off < payload; i++) {
		struct page *page = alloc_page(GFP_KERNEL);

		CHECK(page);
		n = min_t(unsigned int, payload - off, PAGE_SIZE);
		memset(page_address(page), i + 1, n);
		skb_add_rx_frag(skb, i, page, 0, n, PAGE_SIZE);
		off += n;
	}
	skb_shinfo(skb)->gso_type = SKB_GSO_TCPV4;
	skb_shinfo(skb)->gso_size = mss;
	skb_shinfo(skb)->gso_segs = 8;
	CHECK(!tbnet_direct_tcp(skb));
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	CHECK(!tbnet_direct_configure("192.0.2.10", "192.0.2.11",
				      "02:00:00:00:00:0b"));
	CHECK(tbnet_direct_tcp(skb));
	CHECK(netif_skb_features(skb) & NETIF_F_TSO);
	dev->features &= ~NETIF_F_TSO;
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	dev->features |= NETIF_F_TSO;
	skb->skb_iif = 2;
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	skb->skb_iif = 0;
	skb->encapsulation = 1;
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	skb->encapsulation = 0;
	__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), 1);
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	__vlan_hwaccel_clear_tag(skb);
	eth->h_dest[5] ^= 1;
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	eth->h_dest[5] ^= 1;
	ip->saddr ^= htonl(1);
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	ip->saddr ^= htonl(1);
	ip->daddr = htonl(0xc0000201);
	CHECK(!(netif_skb_features(skb) & NETIF_F_TSO));
	ip->daddr = htonl(0xc000020b);
	CHECK(netif_skb_features(skb) & NETIF_F_TSO);
	s = skb_copy(skb, GFP_KERNEL);
	CHECK(s);
	ip_hdr(s)->daddr = htonl(0xc0000201);
	ip_send_check(ip_hdr(s));
	tcp_hdr(s)->check = ~tcp_v4_check(20 + payload, ip->saddr, ip_hdr(s)->daddr, 0);
	skb_shinfo(s)->gso_size = 1448;
	skb_shinfo(s)->gso_segs = DIV_ROUND_UP(payload, 1448);
	list = skb_gso_segment(s, netif_skb_features(s));
	consume_skb(s);
	CHECK(!IS_ERR_OR_NULL(list));
	n = 0;
	for (s = list; s; s = s->next) {
		CHECK(!skb_is_gso(s) && s->len <= ETH_HLEN + 1500);
		n++;
	}
	CHECK(n == DIV_ROUND_UP(payload, 1448));
	CHECK(tbnet_start_xmit(skb, dev) == NETDEV_TX_OK);
	skb = NULL;
	CHECK(posted == 16 && net->tx_ring.cons == 16);
	off = 0;
	for (i = 0; i < posted; ++i) {
		struct tbnet_frame *f = &net->tx_ring.frames[i];
		struct thunderbolt_ip_frame_header *h = page_address(f->page);

		CHECK(le16_to_cpu(h->frame_index) == i && le32_to_cpu(h->frame_count) == posted);
		n = le32_to_cpu(h->frame_size);
		CHECK(n <= TBNET_MAX_PAYLOAD_SIZE && off + n <= SZ_64K);
		memcpy(wire + off, h + 1, n);
		off += n;
	}
	CHECK(off == 54 + payload);
	ip = (void *)(wire + ETH_HLEN);
	CHECK(!ip_fast_csum(ip, 5));
	CHECK(!tcp_v4_check(20 + payload, ip->saddr, ip->daddr,
			    csum_partial(ip + 1, 20 + payload, 0)));
	for (i = 0; i < payload; ++i)
		CHECK(wire[54 + i] == i / PAGE_SIZE + 1);
	pr_notice("DIRECT_PASS bytes=%u frames=%u checksum=ok fallback=ok\n", off, posted);
	ret = 0;
out:
	if (!IS_ERR_OR_NULL(list))
		kfree_skb_list(list);
	kfree_skb(skb);
	kfree(wire);
	return ret;
}

static int __init exercise(struct tbnet *net)
{
	struct page_pool_stats stats = {};
	struct tb_ring rx = {}, tx = { .is_tx = true };
	struct tbnet_ring *r = &net->rx_ring;
	struct page *untouched;
	int n, ret = -EINVAL;
	u8 last;

	net->rx_ring.ring = &rx;
	net->tx_ring.ring = &tx;
	net->remote_transmit_path = 1;
	netif_carrier_off(net->dev);
	net->login_sent = net->login_received = true;
	alloc_until_failure = 17;
	tbnet_connected_work(&net->connected_work);
	CHECK(!r->pool && !rx.running && !tx.running && !r->prod);
	alloc_until_failure = -1;
	net->login_sent = true;
	tbnet_connected_work(&net->connected_work);
	CHECK(r->pool && rx.running && tx.running);
	CHECK(!check_direct(net));
	CHECK(tbnet_available_buffers(r) == TBNET_RING_SIZE);
	untouched = r->frames[3].page;
	alloc_until_failure = 0;
	supply(net, 0, 1, 1514);
	CHECK(received && received->len == 1500 && received->pp_recycle);
	CHECK(tbnet_available_buffers(r) == TBNET_RING_SIZE - 1);
	CHECK(!r->frames[0].page && r->frames[3].page == untouched);
	consume_skb(received);
	received = NULL;
	alloc_until_failure = -1;
	enqueue_status = -ESHUTDOWN;
	CHECK(tbnet_refill_rx(net) == -ESHUTDOWN && !r->frames[0].page);
	enqueue_status = 0;
	CHECK(!tbnet_refill_rx(net) && r->frames[0].page);

	for (n = 0; n < 1024; n++) {
		supply(net, 0, 3, 4084);
		supply(net, 1, 3, 4084);
		CHECK(net->skb && !received);
		supply(net, 2, 3, 846);
		CHECK(!net->skb && received && received->len == 9000);
		CHECK(received->pp_recycle && skb_shinfo(received)->nr_frags == 2);
		CHECK(!skb_copy_bits(received, 8999, &last, 1) && last == 0x12);
		consume_skb(received);
		received = NULL;
	}
	CHECK(page_pool_get_stats(r->pool, &stats));
	CHECK(stats.recycle_stats.cached + stats.recycle_stats.ring >= 3000);
	supply(net, 0, 2, 4084);
	supply(net, 1, 2, 816);
	CHECK(received && received->len == 4886);
	supply(net, 0, 3, 4084);
	CHECK(net->skb);
	netif_carrier_off(net->dev);
	tbnet_stop_rings(net);
	CHECK(!net->skb && !r->pool && !rx.running && !tx.running);
	consume_skb(received);
	received = NULL;
	tbnet_connected_work(&net->connected_work);
	CHECK(r->pool && tbnet_available_buffers(r) == TBNET_RING_SIZE);
	supply(net, 0, 1, 1514);
	CHECK(received && received->len == 1500);
	pr_notice("POOL_PASS jumbo=1024 recycled=%llu refill=ok reconnect=ok\n",
		  stats.recycle_stats.cached + stats.recycle_stats.ring);
	ret = 0;
out:
	consume_skb(received);
	if (r->pool)
		tbnet_stop_rings(net);
	return ret;
}

static int __init exercise_init(void)
{
	struct pci_dev *pdev;
	struct net_device *dev;
	struct tbnet *net;
	int ret;

	if (!hypervisor_is_type(X86_HYPER_KVM))
		return -ENODEV;
	pdev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, NULL);
	if (!pdev)
		return -ENODEV;
	dma_dev_test = &pdev->dev;
	dev = alloc_etherdev(sizeof(*net));
	if (!dev) {
		pci_dev_put(pdev);
		return -ENOMEM;
	}
	net = netdev_priv(dev);
	net->dev = dev;
	mutex_init(&net->connection_lock);
	netif_napi_add(dev, &net->napi, tbnet_poll);
	ret = exercise(net);
	netif_napi_del(&net->napi);
	free_netdev(dev);
	pci_dev_put(pdev);
	return ret;
}

static void __exit exercise_exit(void) {}
module_init(exercise_init);
module_exit(exercise_exit);
