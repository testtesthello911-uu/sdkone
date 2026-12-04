package com.softstudio.sdkone

import com.softstudio.sdkone.internal.Native

/**
 * Network handover controls: [SdkOne.network].
 *
 * `SdkOneAndroid.start` reports network changes itself from a
 * ConnectivityManager callback, so most apps never call [changed].
 *
 * NAT traversal is ICE + servers, nothing else: there is no separate NAT
 * API to build.  The NAT surface is [setIceEnabled] (gather or not),
 * [setStunServer] / [Account.setIceServers] (which server to learn a public
 * address from) and [setHandoverPolicy] (what a handover does with an ICE
 * call).  A call with ICE on but no STUN or TURN server offers only local
 * addresses, which a peer across NAT cannot reach.
 */
class SdkOneNetwork internal constructor() {
    private val gate get() = SdkOne.gate

    /** Tell the stack the network may have changed.  Coalesced and cheap when
     *  nothing changed; progress arrives as [SdkOneEvent.Network]. */
    fun changed() = gate.read(null, "medut_network_changed") {
        check(Native.networkChanged(), "medut_network_changed")
    }

    /** Replace the global STUN server ("stun:host[:port]").  Next-call scope:
     *  the next call's gather — and an ICE restart's re-gather — reads the
     *  new server; a call already up keeps its candidates.  null clears it.
     *  A configured ice_servers list wins over this legacy field. */
    fun setStunServer(server: String?) = gate.read(null, "medut_set_stun_server") {
        Native.setStunServer(server)
    }

    /** Enable or disable ICE globally.  Next-call scope.  Note the OR: this
     *  cannot switch off an account with ICE enabled — see
     *  [Account.setIceEnabled]. */
    fun setIceEnabled(enabled: Boolean) = gate.read(null, "medut_set_ice_enabled") {
        Native.setIceEnabled(enabled)
    }

    /** Enable or disable DNS SRV failover globally.  A failover already in
     *  progress keeps walking the targets it resolved; the change takes
     *  effect from the next registration attempt. */
    fun setDnsSrvFailover(enabled: Boolean) = gate.read(null, "medut_set_dns_srv_failover") {
        Native.setDnsSrvFailover(enabled)
    }

    /** Replace the global outbound proxy ("sip:host[:port]" or a full SIP
     *  URI); null clears it.  Next-REGISTER scope: an account without its
     *  own [AccountConfig.outboundProxy] reads the global value when it
     *  (re-)registers, so the new route applies from that account's next
     *  REGISTER; a registration already up keeps its route and a call up
     *  is never touched.  There is no separate proxy-credentials field:
     *  a proxy digest challenge is answered with the account's own auth
     *  credentials. */
    fun setOutboundProxy(proxy: String?) = gate.read(null, "medut_set_outbound_proxy") {
        Native.setOutboundProxy(proxy)
    }

    /** Replace the global TURN server, with its credentials; null clears
     *  it.  Next-gather scope, through the same legacy single-server path
     *  as [setStunServer]: the next call's gather reads the new server.
     *  A configured global or per-account ice-servers list wins over
     *  this field. */
    fun setTurnServer(server: IceServer?) = gate.read(null, "medut_set_turn_server") {
        Native.setTurnServer(server?.url, server?.username, server?.password)
    }

    /** Set the keep-alive probe interval in milliseconds; 0 disables the
     *  probe.  Read live every time an account's probe timer is armed,
     *  so the new interval applies from the next probe of every
     *  registered account — no re-REGISTER, no restart. */
    fun setKeepaliveIntervalMs(ms: Int) = gate.read(null, "medut_set_keepalive_interval_ms") {
        require(ms >= 0) { "keepalive interval must be >= 0, was $ms" }
        Native.setKeepaliveIntervalMs(ms)
    }

    /** Set the global media-encryption (SRTP) mode.  Next-call scope: an
     *  account without its own [AccountConfig.mediaEncryption] uses this
     *  value at call setup, so the change applies from the next call (or
     *  a re-INVITE that renegotiates media); a call already up keeps the
     *  crypto it negotiated. */
    fun setMediaEncryption(mode: MediaEncryption) = gate.read(null, "medut_set_media_encryption") {
        check(Native.setMediaEncryption(mode.value), "medut_set_media_encryption")
    }

    /** Set the address-family preference.  The unified settings surface
     *  treats this as a start-time (T1) setting and rejects changing it
     *  while the stack is running — see [SdkSettings]; this raw setter
     *  exists for completeness and applies to the next start. */
    fun setPreferIpv6(prefer: Boolean) = gate.read(null, "medut_set_prefer_ipv6") {
        Native.setPreferIpv6(prefer)
    }

    /** Pin the nameservers the engine resolves with (v14, S1-3) —
     *  the per-engine custom-DNS setter: the app passes the resolvers
     *  from its own settings (Ps6w) or from
     *  ConnectivityManager.getLinkProperties().dnsServers.  Delegates
     *  to [SdkOneDns.setNameserversCsv]; an empty list clears the pin
     *  and the stack re-reads the system source.  No hardcoded
     *  fallback nameserver: a wrong resolver is worse than none. */
    fun setDnsServers(dnsServers: List<String>) =
        SdkOne.dns.setNameserversCsv(dnsServers.filter { it.isNotBlank() }.joinToString(","))

    /** Built-in interface poll period in seconds; 0 disables it. */
    fun setMonitorInterval(seconds: Int) = gate.read(null, "medut_network_set_monitor_interval") {
        check(Native.networkSetMonitorInterval(seconds), "medut_network_set_monitor_interval")
    }

    fun setHandoverPolicy(reinviteCalls: Boolean, hangupOnFailure: Boolean) =
        gate.read(null, "medut_network_set_handover_policy") {
            /* v14: hangupOnFailure is accepted and ignored — a failed
             * migration never hangs up a call (see medut.h). */
            check(Native.networkSetHandoverPolicy(reinviteCalls, hangupOnFailure),
                "medut_network_set_handover_policy")
        }

    /** The local IP the stack is using; empty when there is none. */
    val localAddress: String
        get() = gate.read(null, "medut_network_local_addr") { Native.networkLocalAddr().orEmpty() }

    /** False while the device has no usable local address. */
    val isUp: Boolean
        get() = runCatching { gate.read(null, "medut_network_is_up") { Native.networkIsUp() } }
            .getOrDefault(false)

    /** Pin ICE multipath sockets for [ifname] to Android network [handle]
     *  (`Network.getNetworkHandle()`). */
    fun setInterfaceHandle(ifname: String, handle: Long) =
        gate.read(null, "medut_network_set_interface_handle") {
            check(Native.networkSetInterfaceHandle(ifname, handle), "medut_network_set_interface_handle")
        }

    fun clearInterfaceHandle(ifname: String) =
        gate.read(null, "medut_network_clear_interface_handle") {
            check(Native.networkClearInterfaceHandle(ifname), "medut_network_clear_interface_handle")
        }
}
