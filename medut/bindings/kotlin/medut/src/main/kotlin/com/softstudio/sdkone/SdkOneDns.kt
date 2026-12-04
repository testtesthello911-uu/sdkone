package com.softstudio.sdkone

import com.softstudio.sdkone.internal.Native
import java.net.InetAddress

/**
 * DNS nameservers (v14): [SdkOne.dns].
 *
 * Android has no /etc/resolv.conf, so libre's resolver comes up with zero
 * nameservers and every SRV/NAPTR query fails before a packet is sent —
 * which is why a hostname registrar can fail while its IP works.  The
 * SDK's Android layer therefore feeds the resolvers the system reports
 * (ConnectivityManager default-network LinkProperties — the per-network
 * resolvers, VPNs and Private DNS included) automatically on start and
 * on every network change, via [refreshFromSystem].  An app that pins
 * its own servers with [setNameservers] takes over: the automatic feed
 * then steps aside until the pin is cleared.  There is no hardcoded
 * fallback nameserver: a wrong resolver is worse than none.
 *
 * Pinning stops network-change refreshes from overwriting the servers.
 * Clear the pin to go back to the system source.
 */
class SdkOneDns internal constructor() {
    private val gate get() = SdkOne.gate

    /** True while the current nameservers came from an explicit app
     *  pin ([setNameservers] / [setNameserversCsv] with a non-empty
     *  value) rather than from the system feed.  The Android layer's
     *  automatic system-DNS feed checks this and never overwrites an
     *  app pin; [refreshFromSystem] and [clear] reset it. */
    @Volatile
    var isPinnedByApp: Boolean = false
        internal set

    /** Pin nameservers from a list of addresses (their host addresses). */
    fun setNameservers(dnsServers: List<InetAddress>) =
        setNameserversCsv(dnsServers.joinToString(",") { it.hostAddress ?: "" })

    /** Pin nameservers from a CSV, "ip[:port],..." — e.g. "8.8.8.8,1.1.1.1". */
    fun setNameserversCsv(csv: String) {
        isPinnedByApp = csv.isNotBlank()
        applyCsv(csv)
    }

    /** Feed the nameservers the system currently reports (from
     *  ConnectivityManager.getLinkProperties().dnsServers).  This is
     *  the system source, not an app pin: it clears [isPinnedByApp],
     *  and the Android layer calls it automatically on network
     *  changes whenever the app has not pinned its own servers. */
    fun refreshFromSystem(dnsServers: List<InetAddress>) {
        isPinnedByApp = false
        applyCsv(dnsServers.joinToString(",") { it.hostAddress ?: "" })
    }

    private fun applyCsv(csv: String) = gate.read(null, "medut_dns_set_nameservers") {
        check(Native.setDnsNameservers(csv), "medut_dns_set_nameservers")
    }

    /** The pinned nameserver CSV, or "" when nothing is pinned. */
    fun getNameservers(): String = gate.read(null, "medut_dns_get_nameservers") {
        Native.getDnsNameservers() ?: ""
    }

    /** Clear the pin and re-read nameservers from the system source. */
    fun clear() {
        isPinnedByApp = false
        gate.read(null, "medut_dns_set_nameservers") {
            check(Native.setDnsNameservers(null), "medut_dns_set_nameservers")
        }
    }

    /** Re-read nameservers from the system source.  A no-op while pinned. */
    fun refresh() = gate.read(null, "medut_dns_refresh") { Native.dnsRefresh() }
}
