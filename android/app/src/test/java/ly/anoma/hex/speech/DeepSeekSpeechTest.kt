package ly.anoma.hex.speech

import java.io.ByteArrayOutputStream
import java.net.ServerSocket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class DeepSeekSpeechTest {
    private val server = ServerSocket(0)
    private val requests = LinkedBlockingQueue<Pair<String, ByteArray>>()
    private val pcm = shortArrayOf(1, -2, 300, 4)

    @After fun close() = server.close()

    /** Answers one connection per entry of [answers]; a null one is read and never answered. */
    private fun speech(vararg answers: Pair<Int, String>?, key: String = "secret"): DeepSeekSpeech {
        thread(isDaemon = true) {
            for (answer in answers) {
                val socket = runCatching { server.accept() }.getOrNull() ?: return@thread
                val input = socket.getInputStream()
                val head = ByteArrayOutputStream()
                while (!head.toString("ISO-8859-1").endsWith("\r\n\r\n")) head.write(input.read())
                val headers = head.toString("ISO-8859-1")
                val length = Regex("(?i)content-length: (\\d+)").find(headers)!!.groupValues[1].toInt()
                requests.put(headers to input.readNBytes(length))
                if (answer == null) continue
                val body = answer.second.toByteArray()
                socket.getOutputStream().run {
                    write("HTTP/1.1 ${answer.first} X\r\nContent-Length: ${body.size}\r\nConnection: close\r\n\r\n".toByteArray())
                    write(body); flush()
                }
                socket.close()
            }
        }
        return DeepSeekSpeech("http://127.0.0.1:${server.localPort}/v1/tools/asr", retryMs = 1) { key }
    }

    @Test fun sendsTheWavWithTheKeyAndReturnsTheText() {
        val heard = speech(200 to """{"request_id":"r","text":" halo dunia ","duration_ms":1}""").decode(pcm, 3, 1)
        assertEquals("halo dunia", heard.text)
        val (headers, body) = requests.take()
        assertTrue(headers.startsWith("POST /v1/tools/asr HTTP/1.1"))
        assertTrue(headers.contains("Authorization: Bearer secret"))
        val text = String(body, Charsets.ISO_8859_1)
        assertTrue(text.contains("name=\"file\""))
        assertTrue(text.contains(String(wav(pcm, 3), Charsets.ISO_8859_1)))
    }

    @Test fun failuresSayWhatToDo() {
        val expected = listOf(401 to BAD_KEY_NOTE, 402 to NO_BALANCE_NOTE, 500 to "DeepSeek error 500")
        val speech = speech(*expected.map { it.first to "{}" }.toTypedArray())
        for ((status, note) in expected) {
            val heard = speech.decode(pcm, 4, status.toLong())
            assertNull(heard.text); assertEquals(note, heard.note)
        }
    }

    @Test fun aBusyServerIsTriedOnceMore() {
        assertEquals("ok", speech(503 to "{}", 200 to """{"text":"ok"}""").decode(pcm, 4, 1).text)
        assertEquals(2, requests.size)
    }

    @Test fun withoutAKeyNothingIsSent() {
        assertEquals(NO_KEY_NOTE, speech(200 to "{}", key = "").decode(pcm, 4, 1).note)
        assertTrue(requests.isEmpty())
    }

    @Test fun discardingStopsTheRequest() {
        val speech = speech(null)
        val done = CountDownLatch(1)
        thread { assertNull(speech.decode(pcm, 4, 7).text); done.countDown() }
        requests.take()
        speech.abort(7)
        assertTrue("the request stops at once", done.await(5, TimeUnit.SECONDS))
    }

    @Test fun theWavHeaderDescribesTheSamples() {
        val bytes = ByteBuffer.wrap(wav(pcm, 3)).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(50, bytes.capacity())
        assertEquals(42, bytes.getInt(4)); assertEquals(16_000, bytes.getInt(24)); assertEquals(6, bytes.getInt(40))
        assertEquals(300, bytes.getShort(48).toInt())
    }
}
