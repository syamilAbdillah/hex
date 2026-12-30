package ly.anoma.hex.speech

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.KeyStore
import java.util.UUID
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec
import org.json.JSONException
import org.json.JSONObject

/** A dictation's text (null when it failed) and the note that goes with it, if any. */
internal class Heard(val text: String?, val note: String? = null)

internal interface Recognizer {
    /** [job] names this request, so [abort] can stop it. Called on the transcription thread. */
    fun decode(pcm: ShortArray, count: Int, job: Long): Heard
    /** Stops [job]'s request, from any thread: the person discarded it. */
    fun abort(job: Long)
}

internal const val NO_KEY_NOTE = "Add your DeepSeek API key in Hex"
internal const val BAD_KEY_NOTE = "DeepSeek rejected the API key"
internal const val NO_BALANCE_NOTE = "DeepSeek balance is empty"
internal const val BUSY_NOTE = "DeepSeek is busy. Try again."
internal const val OFFLINE_NOTE = "Couldn’t reach DeepSeek"

/** DeepSeek Speech to Text (api-docs.deepseek.com/guides/asr): one WAV per dictation, no language or vocabulary. It
 * takes up to 120 seconds, twice what [MicCapture] records. */
internal class DeepSeekSpeech(private val endpoint: String = ENDPOINT, private val retryMs: Long = 1_000,
                              private val key: () -> String) : Recognizer {
    constructor(context: Context) : this(key = CloudKey(context)::read)

    private val lock = Any()
    private var running: HttpURLConnection? = null
    private var runningJob = 0L
    private var abandoned = 0L

    override fun decode(pcm: ShortArray, count: Int, job: Long): Heard {
        val key = key()
        if (key.isEmpty()) return Heard(null, NO_KEY_NOTE)
        val audio = wav(pcm, count)
        return try {
            var (status, body) = send(audio, key, job)
            if (status == 429 || status == 503) {
                Thread.sleep(retryMs)
                val again = send(audio, key, job)
                status = again.first; body = again.second
            }
            when (status) {
                in 200..299 -> Heard(JSONObject(body).getString("text").trim())
                401 -> Heard(null, BAD_KEY_NOTE)
                402 -> Heard(null, NO_BALANCE_NOTE)
                429, 503 -> Heard(null, BUSY_NOTE)
                else -> Heard(null, "DeepSeek error $status")
            }
        } catch (_: IOException) {
            Heard(null, OFFLINE_NOTE)
        } catch (_: JSONException) {
            Heard(null)
        }
    }

    override fun abort(job: Long) = synchronized(lock) {
        abandoned = job
        if (runningJob == job) running?.disconnect()
        Unit
    }

    private fun send(audio: ByteArray, key: String, job: Long): Pair<Int, String> {
        val boundary = "hex-${UUID.randomUUID()}"
        val head = ("--$boundary\r\nContent-Disposition: form-data; name=\"file\"; filename=\"dictation.wav\"\r\n" +
            "Content-Type: audio/wav\r\n\r\n").toByteArray()
        val tail = "\r\n--$boundary--\r\n".toByteArray()
        val http = URL(endpoint).openConnection() as HttpURLConnection
        synchronized(lock) {
            if (abandoned == job) throw IOException("discarded")
            running = http; runningJob = job
        }
        try {
            http.requestMethod = "POST"
            http.instanceFollowRedirects = false
            http.connectTimeout = 15_000
            http.readTimeout = 60_000
            http.doOutput = true
            http.setRequestProperty("Authorization", "Bearer $key")
            http.setRequestProperty("Content-Type", "multipart/form-data; boundary=$boundary")
            http.setFixedLengthStreamingMode(head.size + audio.size + tail.size)
            http.outputStream.use { it.write(head); it.write(audio); it.write(tail) }
            val status = http.responseCode
            val stream = if (status in 200..299) http.inputStream else http.errorStream
            return status to stream?.use { it.readBytes().decodeToString() }.orEmpty()
        } finally {
            synchronized(lock) { running = null; runningJob = 0 }
            http.disconnect()
        }
    }

    companion object { const val ENDPOINT = "https://api.deepseek.com/v1/tools/asr" }
}

/** 16 kHz mono 16-bit WAV of [pcm]'s first [count] samples. */
internal fun wav(pcm: ShortArray, count: Int): ByteArray {
    val rate = 16_000
    val bytes = ByteBuffer.allocate(44 + count * 2).order(ByteOrder.LITTLE_ENDIAN)
    bytes.put("RIFF".toByteArray()).putInt(36 + count * 2).put("WAVEfmt ".toByteArray())
        .putInt(16).putShort(1).putShort(1).putInt(rate).putInt(rate * 2).putShort(2).putShort(16)
        .put("data".toByteArray()).putInt(count * 2)
    for (i in 0 until count) bytes.putShort(pcm[i])
    return bytes.array()
}

/** The DeepSeek API key, encrypted in Hex's preferences with a key that never leaves the Android Keystore. */
internal class CloudKey(context: Context) {
    private val prefs = context.getSharedPreferences("cloud", Context.MODE_PRIVATE)
    val saved get() = prefs.contains("key")

    fun read(): String {
        val sealed = prefs.getString("key", null) ?: return ""
        return runCatching {
            val bytes = Base64.decode(sealed, Base64.NO_WRAP)
            val cipher = Cipher.getInstance(TRANSFORMATION)
            cipher.init(Cipher.DECRYPT_MODE, secret(), GCMParameterSpec(128, bytes, 0, IV))
            cipher.doFinal(bytes, IV, bytes.size - IV).decodeToString()
        }.getOrDefault("")
    }

    /** Blank removes it. */
    fun write(value: String) {
        val key = value.trim()
        if (key.isEmpty()) { prefs.edit().remove("key").apply(); return }
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.ENCRYPT_MODE, secret())
        val sealed = ByteArrayOutputStream().apply { write(cipher.iv); write(cipher.doFinal(key.toByteArray())) }
        prefs.edit().putString("key", Base64.encodeToString(sealed.toByteArray(), Base64.NO_WRAP)).apply()
    }

    private fun secret(): SecretKey {
        val store = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        (store.getKey(ALIAS, null) as? SecretKey)?.let { return it }
        return KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore").apply {
            init(KeyGenParameterSpec.Builder(ALIAS, KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE).build())
        }.generateKey()
    }

    companion object {
        const val FILE = "cloud"
        private const val ALIAS = "hex-deepseek"
        private const val TRANSFORMATION = "AES/GCM/NoPadding"
        private const val IV = 12
    }
}
