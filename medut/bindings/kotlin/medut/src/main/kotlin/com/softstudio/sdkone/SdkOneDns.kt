package com.softstudio.sdkone

import com.softstudio.sdkone.internal.Native
import java.net.InetAddress

/**
 * DNS nameservers (v14): [SdkOne.dns].
 *
 * Android has no /etc/resolv.conf, so libre's resolver comes up with zero
 * nameservers and every SRV/NAPTR query fails before a packet is sent —
 * which is why a hostname registrar can fail while its IP works.  The app
 * pins the resolvers it reads from ConnectivityManager.getLinkProperties()
 * (the per-network resolvers, VPNs and Private DNS included) and the stack
 * then never re-reads a source that cannot answer.  There is no hardcoded
 * fallback nameserver: a wrong resolver is worse than none.
 *
 * Pinning stops network-change refreshes from overwriting the servers.
 * Clear the pin to go back to the system source.
 */
class SdkOneDns internal constructor() {
    private val gate get() = SdkOne.gate

    /** Pin nameservers from a list of addresses (their host addresses). */
    fun setNameservers(dnsServers: List<InetAddress>) =
        setNameserversCsv(dnsServers.joinToString(",") { it.hostAddress ?: "" })

    /** Pin nameservers from a CSV, "ip[:port],..." — e.g. "8.8.8.8,1.1.1.1". */
    fun setNameserversCsv(csv: String) = gate.read(null, "medut_dns_set_nameservers") {
        check(Native.setDnsNameservers(csv), "medut_dns_set_nameservers")
    }

    /** Pin the nameservers the system currently reports (from
     *  ConnectivityManager.getLinkProperties().dnsServers). */
    fun refreshFromSystem(dnsServers: List<InetAddress>) = setNameservers(dnsServers)

    /** The pinned nameserver CSV, or "" when nothing is pinned. */
    fun getNameservers(): String = gate.read(null, "medut_dns_get_nameservers") {
        Native.getDnsNameservers() ?: ""
    }

    /** Clear the pin and re-read nameservers from the system source. */
    fun clear() = gate.read(null, "medut_dns_set_nameservers") {
        check(Native.setDnsNameservers(null), "medut_dns_set_nameservers")
    }

    /** Re-read nameservers from the system source.  A no-op while pinned. */
    fun refresh() = gate.read(null, "medut_dns_refresh") { Native.dnsRefresh() }
}
