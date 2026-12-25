package com.br4.port

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import kotlin.concurrent.thread

/** First screen: pick the ISO once, options, and play. */
class LauncherActivity : Activity() {
    private val REQ_ISO = 1
    private val prefs by lazy { getSharedPreferences("br4", MODE_PRIVATE) }
    private lateinit var status: TextView
    private lateinit var playBtn: Button
    private lateinit var wideBtn: Button
    private lateinit var fpsBtn: Button

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val d = resources.displayMetrics.density
        fun dp(v: Int) = (v * d).toInt()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(24), dp(16), dp(24), dp(16))
            setBackgroundColor(Color.rgb(18, 10, 10))
        }
        val title = TextView(this).apply {
            text = "BLOODY ROAR 4"
            textSize = 30f
            typeface = Typeface.DEFAULT_BOLD
            setTextColor(Color.rgb(230, 60, 50))
            gravity = Gravity.CENTER
        }
        status = TextView(this).apply {
            textSize = 14f
            setTextColor(Color.rgb(220, 210, 200))
            gravity = Gravity.CENTER
            setPadding(0, dp(6), 0, dp(10))
        }
        root.addView(title)
        root.addView(status)

        fun button(label: String, primary: Boolean = false, onClick: () -> Unit) = Button(this).apply {
            text = label
            isAllCaps = false
            textSize = 16f
            setTextColor(Color.WHITE)
            background = GradientDrawable().apply {
                cornerRadius = dp(10).toFloat()
                setColor(if (primary) Color.rgb(150, 25, 20) else Color.rgb(55, 40, 38))
            }
            setOnClickListener { onClick() }
            layoutParams = LinearLayout.LayoutParams(0, dp(52), 1f).apply { setMargins(dp(5), dp(5), dp(5), dp(5)) }
        }
        fun row(vararg views: View) = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            views.forEach { addView(it) }
        }

        playBtn = button("Jogar", true) { startGame() }
        root.addView(row(playBtn))
        root.addView(row(button("Escolher ISO do jogo") { pickIso() }))

        wideBtn = button("") { prefs.edit().putBoolean("wide", !prefs.getBoolean("wide", true)).apply(); refresh() }
        fpsBtn = button("") { prefs.edit().putBoolean("fps120", !prefs.getBoolean("fps120", true)).apply(); refresh() }
        root.addView(row(wideBtn, fpsBtn, button("Personalizar controles") { startActivity(Intent(this, PadEditorActivity::class.java)) }))

        val note = TextView(this).apply {
            textSize = 12f
            setTextColor(Color.rgb(150, 140, 130))
            gravity = Gravity.CENTER
            setPadding(0, dp(10), 0, 0)
            text = "Use a sua própria cópia do jogo (ISO americana, SLUS-20795). " +
                "Controle Bluetooth funciona e esconde os botões da tela."
        }
        root.addView(note)
        setContentView(ScrollView(this).apply { addView(root); setBackgroundColor(Color.rgb(18, 10, 10)) })
        refresh()
    }

    private fun refresh() {
        val ready = IsoDisc.isReady(this)
        status.text = if (ready) "Jogo pronto." else "Escolha a ISO do Bloody Roar 4 (americana, SLUS-20795) para começar."
        playBtn.isEnabled = ready; playBtn.alpha = if (ready) 1f else 0.4f
        fpsBtn.text = "Imagem: " + if (prefs.getBoolean("fps120", true)) "120 fps" else "60 fps"
        wideBtn.text = "Tela: " + if (prefs.getBoolean("wide", true)) "16:9" else "4:3"
    }

    private fun pickIso() {
        val i = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
        }
        startActivityForResult(i, REQ_ISO)
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != REQ_ISO || resultCode != RESULT_OK) return
        val uri: Uri = data?.data ?: return
        status.text = "Conferindo a ISO..."
        thread {
            val result = try { IsoDisc.check(this, uri) } catch (e: Exception) { IsoDisc.Result.Error("Erro lendo a ISO: ${e.message}") }
            runOnUiThread {
                when (result) {
                    is IsoDisc.Result.Ok -> {
                        try { contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION) } catch (_: Exception) {}
                        prefs.edit().putString("iso", uri.toString()).apply()
                        refresh()
                    }
                    is IsoDisc.Result.Error -> {
                        refresh()
                        AlertDialog.Builder(this).setTitle("ISO não aceita").setMessage(result.message).setPositiveButton("OK", null).show()
                    }
                }
            }
        }
    }

    private fun startGame() {
        if (!IsoDisc.isExtracted(this)) {
            val uri = Uri.parse(prefs.getString("iso", null) ?: return)
            status.text = "Preparando o jogo..."
            thread {
                val r = try { IsoDisc.check(this, uri) } catch (e: Exception) { IsoDisc.Result.Error("Erro lendo a ISO: ${e.message}. Escolha a ISO de novo.") }
                runOnUiThread {
                    refresh()
                    if (r is IsoDisc.Result.Error) AlertDialog.Builder(this).setTitle("ISO").setMessage(r.message).setPositiveButton("OK", null).show()
                    else if (IsoDisc.isExtracted(this)) startGame()
                }
            }
            return
        }
        startActivity(Intent(this, GameActivity::class.java))
    }

    override fun onResume() {
        super.onResume()
        refresh()
    }
}
