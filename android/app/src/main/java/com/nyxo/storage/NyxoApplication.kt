package com.nyxo.storage

import android.app.Application

/**
 * Process-wide owner of the NYXO session.
 *
 * The session lives here rather than in an activity because Android destroys
 * and recreates activities freely (rotation, process pressure). The engine, the
 * SQLite connection and the TDLib client must outlive that: recreating them on
 * every rotation would reopen the database and open a second Telegram session.
 *
 * So the screens are views onto a long-lived core, exactly as the desktop
 * window is a view onto its controller.
 */
class NyxoApplication : Application() {

    lateinit var session: NyxoSession
        private set

    /** The engine settings the Settings screen edits; read at start(). */
    lateinit var engineSettings: EngineSettings
        private set

    override fun onCreate() {
        super.onCreate()

        // Credentials come from BuildConfig, which reads them from the
        // gitignored local.properties at build time (the Android counterpart of
        // desktop/scripts/telegram.local.bat). They identify the application to
        // Telegram; they are not a user login.
        engineSettings = EngineSettings(this)
        session = NyxoSession(
            dataDir = java.io.File(filesDir, "nyxo"),
            keyStore = MasterKeyStore(this),
            settings = engineSettings,
            apiId = BuildConfig.NYXO_TG_API_ID,
            apiHash = BuildConfig.NYXO_TG_API_HASH
        )

        // Start eagerly on a worker thread so the first screen has real state.
        // A failure is not fatal: Home reports it and offers Retry.
        Thread({ session.start() }, "nyxo-start").start()
    }
}
