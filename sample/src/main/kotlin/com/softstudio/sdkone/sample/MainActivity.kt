package com.softstudio.sdkone.sample

import android.Manifest
import android.app.Activity
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.text.InputType
import android.view.Gravity
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Spinner
import android.widget.TextView
import com.softstudio.sdkone.AccountConfig
import com.softstudio.sdkone.Call
import com.softstudio.sdkone.SdkOne
import com.softstudio.sdkone.SdkOneConfig
import com.softstudio.sdkone.SdkOneEvent
import com.softstudio.sdkone.SdkOneSettings
import com.softstudio.sdkone.Transport
import com.softstudio.sdkone.android.AudioRoute
import com.softstudio.sdkone.android.SdkOneAndroid

/**
 * Minimal demo of SoftStudio SDK One — and the proof that the whole
 * thing runs WITHOUT Firebase (DESIGN.md row 4):
 *
 *  - no google-services.json, no Firebase SDK dependency, no FCM code
 *    anywhere in this app or in the SDK it builds against;
 *  - the DEFAULT (and only) incoming path here is the server-based
 *    always-on: [SdkOneAndroid.setAlwaysOn] starts the foreground
 *    service that holds the persistent SIP registration (TCP/TLS +
 *    30 s keepalive probe), so the server can send an INVITE or a SIP
 *    MESSAGE at any time, even with the app closed;
 *  - FCM is a separate option for apps that want it (SdkOnePush) —
 *    this sample never uses it.
 *
 * To run it: enter the SIP account, tap Register, then (on a second
 * device or from the server) call or message this account.  The call
 * rings through the system UI when Telecom is on; the log below shows
 * every registration, incoming call and incoming message.
 *
 * Battery: the always-on path needs the foreground service (started
 * here) AND the phone's battery-optimization exemption for this app
 * (Settings > Apps > SoftStudio Sample > Battery > Unrestricted) —
 * without the exemption Doze can still delay the connection.  That is
 * an Android limit, not an SDK one.
 */
class MainActivity : Activity() {

    private lateinit var logView: TextView
    private lateinit var statusView: TextView
    private var ringingCall: Call? = null

    // Audio routes (SdkOneAndroid.audioRoutes) + runtime settings.
    private lateinit var routeSpinner: Spinner
    private var routes: List<AudioRoute> = emptyList()
    private var refreshingRoutes = false
    private lateinit var rnnoiseCheck: CheckBox
    private lateinit var iceCheck: CheckBox
    private lateinit var stunInput: EditText

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        // The stack first (Application.onCreate in a real app), then the
        // always-on service — the default path, before any account.
        SdkOneAndroid.start(
            this,
            SdkOneConfig(keepaliveIntervalMs = 30_000, keepaliveReregister = true),
        )
        SdkOneAndroid.setAlwaysOn(this, true)
        requestPermissions()

        val uriInput = EditText(this).apply { hint = "SIP URI (user@host)"; inputType = InputType.TYPE_CLASS_TEXT }
        val passInput = EditText(this).apply {
            hint = "Password"
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
        }
        val serverInput = EditText(this).apply { hint = "Server host (empty = host from URI)"; inputType = InputType.TYPE_CLASS_TEXT }
        val transportSpinner = Spinner(this).apply {
            adapter = ArrayAdapter(this@MainActivity,
                android.R.layout.simple_spinner_dropdown_item,
                listOf("TLS (always-on)", "TCP (always-on)", "UDP"))
        }
        val registerButton = Button(this).apply { text = "Register (always-on)" }
        val answerButton = Button(this).apply { text = "Answer"; isEnabled = false }
        val hangupButton = Button(this).apply { text = "Hangup"; isEnabled = false }
        // Audio route: fed by SdkOneAndroid.audioRoutes.list(); re-rendered
        // on plug/unplug through addAudioRouteListener below.
        routeSpinner = Spinner(this)
        routeSpinner.onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
            override fun onItemSelected(parent: AdapterView<*>?, view: android.view.View?, pos: Int, id: Long) {
                if (refreshingRoutes || pos !in routes.indices) return
                val routeId = routes[pos].id
                runCatching {
                    routes = SdkOneAndroid.audioRoutes.select(routeId)
                    log("Audio route: $routeId")
                }.onFailure { log("Route select failed: $it") }
            }
            override fun onNothingSelected(parent: AdapterView<*>?) {}
        }
        // Runtime settings (SdkOneSettings): RNNoise toggle, STUN field,
        // ICE toggle, plus the one-tap best-quality preset.
        rnnoiseCheck = CheckBox(this).apply { text = "RNNoise denoising"; isChecked = true }
        iceCheck = CheckBox(this).apply { text = "ICE enabled"; isChecked = true }
        stunInput = EditText(this).apply {
            hint = "STUN server (stun:host:port)"
            inputType = InputType.TYPE_CLASS_TEXT
            // No prefilled server: the SDK ships no default STUN
            // address — the user types their own, like a real app's
            // settings screen would ask for.
        }
        val applyStunButton = Button(this).apply { text = "Apply STUN server" }
        val bestButton = Button(this).apply { text = "Apply best settings" }
        statusView = TextView(this).apply { text = "Not registered"; textSize = 16f }
        logView = TextView(this).apply { textSize = 14f }
        val scroll = ScrollView(this).apply { addView(logView) }

        val layout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(32, 32, 32, 32)
            gravity = Gravity.CENTER_HORIZONTAL
            addView(TextView(this@MainActivity).apply {
                text = "SoftStudio Sample — no Firebase, always-on"
                textSize = 18f
            })
            addView(uriInput)
            addView(passInput)
            addView(serverInput)
            addView(transportSpinner)
            addView(registerButton)
            addView(answerButton)
            addView(hangupButton)
            addView(TextView(this@MainActivity).apply { text = "Audio route"; textSize = 16f })
            addView(routeSpinner)
            addView(TextView(this@MainActivity).apply { text = "Settings"; textSize = 16f })
            addView(rnnoiseCheck)
            addView(iceCheck)
            addView(stunInput)
            addView(applyStunButton)
            addView(bestButton)
            addView(statusView)
            addView(scroll)
        }
        setContentView(layout)

        registerButton.setOnClickListener {
            val uri = uriInput.text.toString().trim()
            if (uri.isEmpty()) {
                log("Enter a SIP URI first")
                return@setOnClickListener
            }
            val transport = when (transportSpinner.selectedItemPosition) {
                0 -> Transport.TLS
                1 -> Transport.TCP
                else -> Transport.UDP
            }
            runCatching {
                val bareUri = uri.removePrefix("sip:").removePrefix("sips:")
                val config = AccountConfig(
                    uri = bareUri,
                    password = passInput.text.toString(),
                    transport = transport,
                    serverHost = serverInput.text.toString().trim().ifEmpty { null },
                )
                // Saved first: a process the always-on service (or a
                // reboot) restarts re-creates it from the store.
                SdkOneAndroid.accountStore.save(config)
                val account = SdkOne.account("sip:$bareUri") ?: SdkOne.createAccount(config)
                account.register()
                log("Registering $bareUri over $transport (always-on)")
            }.onFailure { log("Register failed: $it") }
        }
        answerButton.setOnClickListener {
            runCatching { ringingCall?.answer() }.onFailure { log("Answer failed: $it") }
        }
        hangupButton.setOnClickListener {
            runCatching { ringingCall?.hangup() }.onFailure { log("Hangup failed: $it") }
            ringingCall = null
            answerButton.isEnabled = false
            hangupButton.isEnabled = false
        }

        rnnoiseCheck.setOnCheckedChangeListener { _, checked ->
            runCatching { SdkOneSettings.setRnnoise(checked) }
                .onSuccess { log("RNNoise ${if (checked) "on" else "off"}") }
                .onFailure { log("RNNoise failed: $it") }
        }
        iceCheck.setOnCheckedChangeListener { _, checked ->
            runCatching { SdkOneSettings.setIceEnabled(checked) }
                .onSuccess { log("ICE ${if (checked) "on" else "off"}") }
                .onFailure { log("ICE failed: $it") }
        }
        applyStunButton.setOnClickListener {
            runCatching {
                SdkOneSettings.setStunServer(stunInput.text.toString().trim().ifEmpty { null })
            }.onSuccess { log("STUN server applied") }
                .onFailure { log("STUN failed: $it") }
        }
        bestButton.setOnClickListener {
            runCatching { SdkOneSettings.applyAutoBest() }
                .onSuccess {
                    rnnoiseCheck.isChecked = true
                    iceCheck.isChecked = true
                    log("Best settings applied (RNNoise + ICE + SRV + adaptive)")
                }
                .onFailure { log("Best settings failed: $it") }
        }

        // Re-render the route list on plug/unplug (main thread).
        SdkOneAndroid.addAudioRouteListener { refreshRoutes() }
        refreshRoutes()

        SdkOne.addListener { event ->
            when (event) {
                is SdkOneEvent.Registration -> {
                    statusView.text = "Registration: ${event.state}"
                    log("Registration ${event.account?.aor}: ${event.state}" +
                        (event.errorText?.let { " ($it)" } ?: ""))
                }
                is SdkOneEvent.IncomingCall -> {
                    ringingCall = event.call
                    answerButton.isEnabled = true
                    hangupButton.isEnabled = true
                    log("INCOMING CALL from ${event.fromUri} (always-on, no push)")
                }
                is SdkOneEvent.Message -> {
                    log("INCOMING MESSAGE from ${event.fromUri}: ${event.body}")
                }
                is SdkOneEvent.CallStateChanged -> {
                    log("Call ${event.call.remoteUri}: ${event.state}" +
                        (event.reason?.let { " ($it)" } ?: ""))
                    if (event.call != ringingCall) return@addListener
                    if (event.state.isTerminal) {
                        ringingCall = null
                        answerButton.isEnabled = false
                        hangupButton.isEnabled = false
                    }
                }
                else -> {}
            }
        }
        log("Always-on service started — no Firebase involved.")
    }

    private fun requestPermissions() {
        val needed = mutableListOf<String>()
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) needed += Manifest.permission.POST_NOTIFICATIONS
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED)
            needed += Manifest.permission.RECORD_AUDIO
        // Framework API only (minSdk 24) — no androidx dependency, so the
        // sample builds with nothing but the SDK and the framework.
        if (needed.isNotEmpty()) requestPermissions(needed.toTypedArray(), 1)
    }

    private fun refreshRoutes() {
        runCatching { SdkOneAndroid.audioRoutes.list() }.onSuccess { fresh ->
            routes = fresh
            val labels = fresh.map { r ->
                val name = r.name.ifEmpty { r.kind.name.lowercase().replace('_', ' ') }
                name + if (r.isActive) " (active)" else ""
            }
            refreshingRoutes = true
            routeSpinner.adapter = ArrayAdapter(this,
                android.R.layout.simple_spinner_dropdown_item, labels)
            val active = fresh.indexOfFirst { it.isActive }.coerceAtLeast(0)
            if (fresh.isNotEmpty()) routeSpinner.setSelection(active)
            refreshingRoutes = false
        }.onFailure { log("Route list failed: $it") }
    }

    private fun log(line: String) {
        logView.append(line + "\n")
    }
}
