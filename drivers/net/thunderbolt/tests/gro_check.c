// SPDX-License-Identifier: GPL-2.0
// Guest-only test. The device is never registered. Two locally constructed
// frames stay in the private NAPI context until netif_napi_del() cleans it.
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <net/ip.h>
#include <net/tcp.h>

enum { frame_ip_len = 1500, segment_len = frame_ip_len - sizeof(struct iphdr) };

static struct sk_buff *segment(struct net_device *dev, unsigned int n)
{
	struct sk_buff *skb = alloc_skb(NET_IP_ALIGN + ETH_HLEN + frame_ip_len,
					GFP_KERNEL);
	struct ethhdr *eth;
	struct iphdr *ip;
	struct tcphdr *tcp;

	if (!skb)
		return NULL;
	skb_reserve(skb, NET_IP_ALIGN);
	eth = skb_put_zero(skb, ETH_HLEN);
	ether_addr_copy(eth->h_dest, dev->dev_addr);
	eth->h_source[0] = 2;
	eth->h_source[5] = 1;
	eth->h_proto = htons(ETH_P_IP);
	ip = skb_put_zero(skb, sizeof(*ip));
	ip->version = 4;
	ip->ihl = 5;
	ip->protocol = IPPROTO_TCP;
	ip->ttl = 64;
	ip->frag_off = htons(IP_DF);
	ip->tot_len = htons(frame_ip_len);
	ip->id = htons(100 + n);
	ip->saddr = htonl(0xc0000201);
	ip->daddr = htonl(0xc0000202);
	ip_send_check(ip);
	tcp = skb_put_zero(skb, segment_len);
	tcp->source = htons(5217);
	tcp->dest = htons(42000);
	tcp->seq = htonl(1 + n * (segment_len - sizeof(*tcp)));
	tcp->doff = 5;
	tcp->ack = 1;
	tcp->window = htons(4096);
	tcp->check = tcp_v4_check(segment_len, ip->saddr, ip->daddr,
				  csum_partial(tcp, segment_len, 0));
	skb->protocol = eth_type_trans(skb, dev);
	return skb;
}

static int unused_poll(struct napi_struct *napi, int budget)
{
	return 0;
}

static int check_layout(bool corrected)
{
	struct net_device *dev = alloc_etherdev(sizeof(struct napi_struct));
	struct napi_struct *napi;
	struct sk_buff *first, *second;
	gro_result_t a, b;
	int ret = -ENOMEM;

	if (!dev)
		return ret;
	eth_hw_addr_random(dev);
	dev->features |= NETIF_F_GRO;
	if (corrected)
		dev->needed_headroom = 12;
	else
		dev->hard_header_len += 12;
	napi = netdev_priv(dev);
	netif_napi_add(dev, napi, unused_poll);
	first = segment(dev, 0);
	second = segment(dev, 1);
	if (!first || !second) {
		kfree_skb(first);
		kfree_skb(second);
		goto out;
	}
	local_bh_disable();
	a = napi_gro_receive(napi, first);
	b = napi_gro_receive(napi, second);
	local_bh_enable();
	pr_notice("GRO_LAYOUT %u/%u first=%d second=%d merged=%d\n",
		  dev->hard_header_len, dev->needed_headroom, a, b,
		  b == GRO_MERGED || b == GRO_MERGED_FREE);
	ret = -EINVAL;
	if (a == GRO_HELD &&
	    (corrected ? (b == GRO_MERGED || b == GRO_MERGED_FREE) : b == GRO_HELD))
		ret = 0;
out:
	netif_napi_del(napi);
	free_netdev(dev);
	return ret;
}

static int __init check_init(void)
{
	int ret = check_layout(false);

	return ret ? ret : check_layout(true);
}

static void __exit check_exit(void) {}
module_init(check_init);
module_exit(check_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Offline IPv4 receive aggregation check for the test VM");
