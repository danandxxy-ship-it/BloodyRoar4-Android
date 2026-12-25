package com.br4.port

import android.content.Context
import android.net.Uri
import java.io.File
import java.io.FileInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest

/**
 * Reads the user's Bloody Roar 4 ISO (ISO9660, picked through the Storage Access Framework) without copying it:
 * finds SYSTEM.CNF and the game's executable, checks the executable is the NTSC-U one the APK was built from and
 * extracts only that file (3 MB) next to the app's data. The disc itself is read by the game from the picked file.
 */
object IsoDisc {
    const val ELF_NAME = "SLUS_207.95"
    // SHA-256 of SLUS_207.95 on the NTSC-U disc (SLUS-20795): the code in the APK is a translation of exactly this file.
    private const val ELF_SHA256 = "6d998e509aa036d8a6b20dc8edf7a32f499103e45eddd52626400a6fd155c2cd"

    sealed class Result {
        object Ok : Result()
        data class Error(val message: String) : Result()
    }

    fun elfFile(ctx: Context) = File(ctx.filesDir, "game/$ELF_NAME")

    fun isReady(ctx: Context): Boolean {
        val prefs = ctx.getSharedPreferences("br4", Context.MODE_PRIVATE)
        return prefs.getString("iso", null) != null && elfFile(ctx).length() > 0
    }

    /** Everything the native side needs as real files is there (older installs lack the IOP modules). */
    fun isExtracted(ctx: Context) = elfFile(ctx).length() > 0 && File(ctx.filesDir, "game/MODULES/CDVDSTM.IRX").length() > 0

    private class Entry(val lba: Long, val size: Long, val dir: Boolean)

    fun check(ctx: Context, uri: Uri): Result {
        val pfd = ctx.contentResolver.openFileDescriptor(uri, "r") ?: return Result.Error("Não deu para abrir o arquivo.")
        pfd.use {
            FileInputStream(it.fileDescriptor).channel.use { ch ->
                fun read(pos: Long, n: Int): ByteBuffer {
                    val b = ByteBuffer.allocate(n).order(ByteOrder.LITTLE_ENDIAN)
                    var p = pos
                    while (b.hasRemaining()) {
                        val r = ch.read(b, p)
                        if (r <= 0) break
                        p += r
                    }
                    b.flip()
                    return b
                }
                val pvd = read(16L * 2048, 2048)
                if (pvd.limit() < 2048 || pvd.get(0).toInt() != 1 || String(ByteArray(5).also { a -> pvd.position(1); pvd.get(a) }) != "CD001")
                    return Result.Error("Isso não é uma imagem de disco ISO.")
                val root = Entry(pvd.getInt(156 + 2).toLong() and 0xffffffffL, pvd.getInt(156 + 10).toLong() and 0xffffffffL, true)

                fun list(dir: Entry): Map<String, Entry> {
                    val out = HashMap<String, Entry>()
                    val d = read(dir.lba * 2048, dir.size.toInt().coerceAtMost(1 shl 20))
                    var i = 0
                    while (i < d.limit()) {
                        val len = d.get(i).toInt() and 0xff
                        if (len == 0) { i = (i / 2048 + 1) * 2048; continue }
                        val lba = d.getInt(i + 2).toLong() and 0xffffffffL
                        val size = d.getInt(i + 10).toLong() and 0xffffffffL
                        val flags = d.get(i + 25).toInt()
                        val nl = d.get(i + 32).toInt() and 0xff
                        val name = ByteArray(nl).also { a -> for (k in 0 until nl) a[k] = d.get(i + 33 + k) }
                        val s = String(name, Charsets.ISO_8859_1).substringBefore(';').uppercase()
                        if (nl > 1 || (name[0].toInt() > 1)) out[s] = Entry(lba, size, flags and 2 != 0)
                        i += len
                    }
                    return out
                }

                val files = list(root)
                val cnf = files["SYSTEM.CNF"] ?: return Result.Error("Não é um disco de PS2 (falta SYSTEM.CNF).")
                val cnfText = String(read(cnf.lba * 2048, cnf.size.toInt().coerceAtMost(4096)).let { b -> ByteArray(b.remaining()).also { a -> b.get(a) } }, Charsets.ISO_8859_1)
                val elf = files[ELF_NAME]
                if (elf == null || !cnfText.contains(ELF_NAME)) {
                    val boot = Regex("cdrom0:\\\\([A-Z0-9_.]+)").find(cnfText)?.groupValues?.get(1) ?: "?"
                    return Result.Error("Este disco é $boot. O app precisa do Bloody Roar 4 americano (SLUS-20795).")
                }
                if (elf.size > 16L shl 20) return Result.Error("Executável do jogo inválido.")
                val bytes = read(elf.lba * 2048, elf.size.toInt()).let { b -> ByteArray(b.remaining()).also { a -> b.get(a) } }
                val sha = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { b -> "%02x".format(b) }
                if (sha != ELF_SHA256)
                    return Result.Error("O executável do disco não bate com a versão suportada (NTSC-U SLUS-20795 original). Disco modificado ou outra revisão.")
                val out = elfFile(ctx)
                out.parentFile?.mkdirs()
                out.writeBytes(bytes)
                // the IOP modules (under 1 MB) are opened as files by the runtime; the rest is read from the ISO
                val modules = files["MODULES"] ?: return Result.Error("Faltam os módulos do disco (pasta MODULES).")
                val dir = File(out.parentFile, "MODULES").apply { mkdirs() }
                for ((name, e) in list(modules)) {
                    if (e.dir || e.size > 4L shl 20 || !name.matches(Regex("[A-Z0-9_]+\\.[A-Z0-9]+"))) continue
                    File(dir, name).writeBytes(read(e.lba * 2048, e.size.toInt()).let { b -> ByteArray(b.remaining()).also { a -> b.get(a) } })
                }
            }
        }
        return Result.Ok
    }
}
