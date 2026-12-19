package com.altillimity.satdump

import android.app.NativeActivity
import android.os.Bundle
import android.content.Context
import android.util.AttributeSet
import android.view.inputmethod.InputMethodManager
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputConnectionWrapper
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.ExtractedText
import android.view.inputmethod.ExtractedTextRequest
import java.util.concurrent.LinkedBlockingQueue
import android.util.Log
import android.content.res.AssetManager
import java.io.*

import android.content.Intent
import android.net.Uri

import RealPathUtil

import android.Manifest
import android.support.v4.content.PermissionChecker
import android.support.v4.app.ActivityCompat

import android.content.BroadcastReceiver
import android.content.ClipData
import android.content.ClipboardManager
import android.content.IntentFilter

import android.view.View
import android.view.ViewGroup
import android.view.KeyEvent

import android.widget.RelativeLayout
import android.widget.EditText
import android.text.InputType

import android.view.WindowManager

import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.TimeUnit

fun Intent?.getFilePath(context: Context): String {
    return this?.data?.let { data -> RealPathUtil.getRealPath(context, data) ?: "" } ?: ""
}

fun Intent?.getFilePathDir(context: Context): String {
    return this?.data?.let { data ->
        RealPathUtil.getRealPath(
            context,
            android.provider.DocumentsContract.buildDocumentUriUsingTree(
                data,
                android.provider.DocumentsContract.getTreeDocumentId(data)
            )
        ) ?: ""
    } ?: ""
}

data class ImGuiInputState(
    val text: String,
    val selectionStart: Int,
    val selectionEnd: Int,
    val cursor: Int
)

private const val INPUT_KEY_BACKSPACE = -1
private const val INPUT_KEY_DELETE = -2
private const val INPUT_KEY_LEFT = -3
private const val INPUT_KEY_RIGHT = -4
private const val INPUT_KEY_UP = -5
private const val INPUT_KEY_DOWN = -6
private const val INPUT_KEY_HOME = -7
private const val INPUT_KEY_END = -8
private const val INPUT_KEY_ENTER = -9
private const val INPUT_KEY_TAB = -10

private const val INPUT_CMD_SELECT_ALL = -20
private const val INPUT_CMD_COPY = -21
private const val INPUT_CMD_CUT = -22
private const val INPUT_CMD_PASTE = -23
private const val INPUT_CMD_UNDO = -24
private const val INPUT_CMD_REDO = -25
private const val INPUT_CMD_SET_SELECTION = -26

class SatDumpEditText : EditText {
    var onChar: ((Int) -> Unit)? = null

    // Snapshot of the active ImGui InputText state, maintained by native code.
    @Volatile
    var imguiState: ImGuiInputState? = null

    constructor(context: Context) : super(context)
    constructor(context: Context, attrs: AttributeSet?) : super(context, attrs)
    constructor(context: Context, attrs: AttributeSet?, defStyle: Int) : super(context, attrs, defStyle)

    private fun emit(text: CharSequence?) {
        if (text == null) return
        var i = 0
        while (i < text.length) {
            val codePoint = Character.codePointAt(text, i)
            onChar?.invoke(codePoint)
            i += Character.charCount(codePoint)
        }
    }

    private fun mapKeyCode(keyCode: Int): Int? {
        return when (keyCode) {
            KeyEvent.KEYCODE_DEL -> INPUT_KEY_BACKSPACE
            KeyEvent.KEYCODE_FORWARD_DEL -> INPUT_KEY_DELETE
            KeyEvent.KEYCODE_DPAD_LEFT -> INPUT_KEY_LEFT
            KeyEvent.KEYCODE_DPAD_RIGHT -> INPUT_KEY_RIGHT
            KeyEvent.KEYCODE_DPAD_UP -> INPUT_KEY_UP
            KeyEvent.KEYCODE_DPAD_DOWN -> INPUT_KEY_DOWN
            KeyEvent.KEYCODE_MOVE_HOME -> INPUT_KEY_HOME
            KeyEvent.KEYCODE_MOVE_END -> INPUT_KEY_END
            KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> INPUT_KEY_ENTER
            KeyEvent.KEYCODE_TAB -> INPUT_KEY_TAB
            KeyEvent.KEYCODE_CUT -> INPUT_CMD_CUT
            KeyEvent.KEYCODE_COPY -> INPUT_CMD_COPY
            KeyEvent.KEYCODE_PASTE -> INPUT_CMD_PASTE
            else -> null
        }
    }

    private fun consumeKeyEvent(event: KeyEvent): Boolean {
        val code = mapKeyCode(event.keyCode) ?: return false
        if (event.action == KeyEvent.ACTION_DOWN)
            onChar?.invoke(code)
        return true
    }

    private fun contextMenuCommand(id: Int): Int {
        return when (id) {
            android.R.id.selectAll -> INPUT_CMD_SELECT_ALL
            android.R.id.copy -> INPUT_CMD_COPY
            android.R.id.cut -> INPUT_CMD_CUT
            android.R.id.paste -> INPUT_CMD_PASTE
            android.R.id.undo -> INPUT_CMD_UNDO
            android.R.id.redo -> INPUT_CMD_REDO
            else -> 0
        }
    }

    private fun queueCommand(command: Int) {
        if (command == INPUT_CMD_SELECT_ALL) {
            imguiState?.let { state ->
                imguiState = state.copy(
                    selectionStart = 0,
                    selectionEnd = state.text.length,
                    cursor = state.text.length
                )
            }
        }
        onChar?.invoke(command)
    }

    private fun queueDelete(beforeLength: Int, afterLength: Int): Boolean {
        if (beforeLength > 0) {
            var i = 0
            while (i < beforeLength) {
                onChar?.invoke(INPUT_KEY_BACKSPACE)
                i++
            }
        }
        if (afterLength > 0) {
            var i = 0
            while (i < afterLength) {
                onChar?.invoke(INPUT_KEY_DELETE)
                i++
            }
        }
        return true
    }

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection? {
        val base = super.onCreateInputConnection(outAttrs) ?: return null
        return object : InputConnectionWrapper(base, false) {

            override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
                emit(text)
                return true
            }

            override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
                return true
            }

            override fun finishComposingText(): Boolean {
                return true
            }

            override fun getSelectedText(flags: Int): CharSequence? {
                val state = imguiState ?: return null
                val a = minOf(state.selectionStart, state.selectionEnd).coerceIn(0, state.text.length)
                val b = maxOf(state.selectionStart, state.selectionEnd).coerceIn(0, state.text.length)
                return if (a == b) null else state.text.substring(a, b)
            }

            override fun getExtractedText(request: ExtractedTextRequest?, flags: Int): ExtractedText? {
                val state = imguiState ?: return null
                val extracted = ExtractedText()
                extracted.text = state.text
                extracted.startOffset = 0
                extracted.partialStartOffset = -1
                extracted.partialEndOffset = -1
                extracted.selectionStart = state.selectionStart.coerceIn(0, state.text.length)
                extracted.selectionEnd = state.selectionEnd.coerceIn(0, state.text.length)
                extracted.cursor = state.cursor.coerceIn(0, state.text.length)
                return extracted
            }

            override fun getTextBeforeCursor(length: Int, flags: Int): CharSequence? {
                val state = imguiState ?: return null
                val cursor = state.cursor.coerceIn(0, state.text.length)
                val start = if (length <= 0) 0 else maxOf(0, cursor - length)
                return state.text.substring(start, cursor)
            }

            override fun getTextAfterCursor(length: Int, flags: Int): CharSequence? {
                val state = imguiState ?: return null
                val cursor = state.cursor.coerceIn(0, state.text.length)
                val end = if (length <= 0) state.text.length else minOf(state.text.length, cursor + length)
                return state.text.substring(cursor, end)
            }

            override fun setSelection(start: Int, end: Int): Boolean {
                val state = imguiState
                if (state != null) {
                    val s = start.coerceIn(0, state.text.length)
                    val e = end.coerceIn(0, state.text.length)
                    imguiState = state.copy(selectionStart = s, selectionEnd = e, cursor = e)
                }
                onChar?.invoke(INPUT_CMD_SET_SELECTION)
                onChar?.invoke(start)
                onChar?.invoke(end)
                return true
            }

            override fun performContextMenuAction(id: Int): Boolean {
                val command = contextMenuCommand(id)
                if (command != 0) {
                    queueCommand(command)
                    return true
                }
                return false
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                return queueDelete(beforeLength, afterLength)
            }

            override fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int): Boolean {
                return queueDelete(beforeLength, afterLength)
            }

            override fun sendKeyEvent(event: KeyEvent?): Boolean {
                if (event == null) return false
                return consumeKeyEvent(event)
            }
        }
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (consumeKeyEvent(event)) return true
        return super.dispatchKeyEvent(event)
    }

    override fun onTextContextMenuItem(id: Int): Boolean {
        val command = contextMenuCommand(id)
        if (command != 0) {
            queueCommand(command)
            return true
        }
        return super.onTextContextMenuItem(id)
    }
}

class MainActivity : NativeActivity() {
    private val TAG: String = "SatDump"

    fun checkAndAsk(permission: String) {
        if (PermissionChecker.checkSelfPermission(this, permission) != PermissionChecker.PERMISSION_GRANTED) {
            ActivityCompat.requestPermissions(this, arrayOf(permission), 1)
        }
    }

    private var ACTION_USB_PERMISSION = "libusb.android.USB_PERMISSION"

    private var usbReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (ACTION_USB_PERMISSION == intent.action) {
                synchronized(this) {
                    val _this = context as MainActivity
                    Log.w(TAG, "Got Intent Reply USB!!!! Reset Activity (libusb bug?)")
                    _this.recreate()
                }
            }
        }
    }

    public var mLayout: ViewGroup? = null
    @Volatile
    public var editText: SatDumpEditText? = null

    private var unicodeCharacterQueue: LinkedBlockingQueue<Int> = LinkedBlockingQueue()


    // ---------------------------------------------------------------------
    // Log export
    //
    // SatDump writes satdump-YYYYMMDDTHHMMSS.log into filesDir. That directory
    // is private and not reachable from a file manager once the DocumentsProvider
    // mount is gone, so copy the logs to
    //   /storage/emulated/0/Android/data/<package>/files/logs/
    // on every start. Also capture a logcat snapshot named
    //   satdump-Android-YYYYMMDDTHHMMSS.log
    // next to them. Every step is best-effort: a permission/storage error must
    // never prevent the app from loading.
    // ---------------------------------------------------------------------

    private fun logTimestamp(): String =
        SimpleDateFormat("yyyyMMdd'T'HHmmss", Locale.US).format(Date())

    private fun getExternalLogsDir(): File? {
        return try {
            val base = getExternalFilesDir(null) ?: return null
            val dir = File(base, "logs")
            if (!dir.exists() && !dir.mkdirs()) {
                Log.w(TAG, "Cannot create external log directory: " + dir.absolutePath)
                return null
            }
            if (!dir.isDirectory || !dir.canWrite()) {
                Log.w(TAG, "External log directory is not writable: " + dir.absolutePath)
                return null
            }
            dir
        } catch (e: Throwable) {
            Log.w(TAG, "External log directory unavailable: " + e.message)
            null
        }
    }

    private fun copyLogsToExternal(): Int {
        val dir = getExternalLogsDir() ?: return 0
        var copied = 0
        try {
            val files = filesDir.listFiles() ?: return 0
            for (f in files) {
                if (!f.isFile) continue
                if (!f.name.startsWith("satdump-") || !f.name.endsWith(".log")) continue
                try {
                    FileInputStream(f).use { input ->
                        FileOutputStream(File(dir, f.name)).use { output ->
                            input.copyTo(output)
                        }
                    }
                    copied++
                } catch (e: Throwable) {
                    Log.w(TAG, "Failed to copy " + f.name + ": " + e.message)
                }
            }
            Log.i(TAG, "Copied " + copied + " log(s) to " + dir.absolutePath)
        } catch (e: Throwable) {
            Log.w(TAG, "Log copy failed: " + e.message)
        }
        return copied
    }

    private fun dumpAndroidLog(): File? {
        val dir = getExternalLogsDir() ?: filesDir
        val outFile = File(dir, "satdump-Android-" + logTimestamp() + ".log")
        try {
            val pkgInfo = packageManager.getPackageInfo(packageName, 0)
            outFile.bufferedWriter().use { writer ->
                writer.write("# SatDump Android log\n")
                writer.write("# package : " + packageName + "\n")
                writer.write("# version : " + pkgInfo.versionName + " (" + pkgInfo.versionCode + ")\n")
                writer.write("# device  : " + android.os.Build.MANUFACTURER + " " +
                        android.os.Build.MODEL + ", Android " + android.os.Build.VERSION.RELEASE +
                        " (API " + android.os.Build.VERSION.SDK_INT + ")\n")
                writer.write("# date    : " + Date().toString() + "\n\n")

                val pb = ProcessBuilder(
                    "/system/bin/logcat", "-b", "all", "-d",
                    "-v", "threadtime", "-t", "20000"
                )
                pb.redirectErrorStream(true)
                val process = pb.start()
                process.inputStream.bufferedReader().use { reader ->
                    reader.copyTo(writer)
                }
                if (!process.waitFor(8, TimeUnit.SECONDS)) {
                    process.destroy()
                    writer.write("\n[logcat timed out]\n")
                }
                writer.write("\n# end of logcat\n")
            }
            Log.i(TAG, "Android log written to " + outFile.absolutePath)
            return outFile
        } catch (e: Throwable) {
            Log.w(TAG, "Android log capture failed: " + e.message)
            try {
                outFile.appendText("\n[logcat capture failed: " + e + "]\n")
            } catch (_: Throwable) {
            }
            return null
        }
    }

    private fun installCrashLogger() {
        val previous = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { thread, throwable ->
            try {
                val dir = getExternalLogsDir() ?: filesDir
                val f = File(dir, "satdump-Android-crash-" + logTimestamp() + ".log")
                f.bufferedWriter().use { writer ->
                    writer.write("# SatDump Android crash\n")
                    writer.write("# thread  : " + thread.name + "\n")
                    writer.write("# date    : " + Date().toString() + "\n\n")
                    throwable.printStackTrace(java.io.PrintWriter(writer))
                }
            } catch (e: Throwable) {
                Log.w(TAG, "Crash log write failed: " + e.message)
            }
            previous?.uncaughtException(thread, throwable)
        }
    }

    private fun startLogExport() {
        Thread {
            // Copy existing logs right away, then again after init so the current
            // satdump-*.log is included, and finally grab the Android layer logs.
            try {
                copyLogsToExternal()
            } catch (e: Throwable) {
                Log.w(TAG, "Early log copy failed: " + e.message)
            }

            try {
                Thread.sleep(3000)
            } catch (_: InterruptedException) {
                // Continue and export whatever is available.
            }

            try {
                copyLogsToExternal()
            } catch (e: Throwable) {
                Log.w(TAG, "Startup log copy failed: " + e.message)
            }

            try {
                dumpAndroidLog()
            } catch (e: Throwable) {
                Log.w(TAG, "Android log dump failed: " + e.message)
            }
        }.apply {
            isDaemon = true
            name = "SatDumpLogExport"
            start()
        }
    }

    public override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        checkAndAsk(Manifest.permission.WRITE_EXTERNAL_STORAGE)
        checkAndAsk(Manifest.permission.READ_EXTERNAL_STORAGE)
        checkAndAsk(Manifest.permission.INTERNET)

        val filter = IntentFilter(ACTION_USB_PERMISSION)
        registerReceiver(usbReceiver, filter)

        getWindow().getDecorView().setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
        )
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        mLayout = RelativeLayout(this)
        val et = SatDumpEditText(this)
        et.onChar = { code -> unicodeCharacterQueue.offer(code) }

        mLayout!!.addView(et, RelativeLayout.LayoutParams(10000, 10000))
        et.setVisibility(View.VISIBLE)
        et.setInputType(
            InputType.TYPE_CLASS_TEXT or
                InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS or
                InputType.TYPE_TEXT_FLAG_MULTI_LINE
        )
        et.setText(" ")
        et.setSelection(1)
        et.requestFocus()

        editText = et
        setContentView(mLayout)

        // Best-effort: never let log export prevent the app from starting.
        try {
            installCrashLogger()
        } catch (e: Throwable) {
            Log.w(TAG, "Crash logger setup failed: " + e.message)
        }
        try {
            startLogExport()
        } catch (e: Throwable) {
            Log.w(TAG, "Log export setup failed: " + e.message)
        }
    }

    public fun getAppDir(): String {
        val fdir = getFilesDir().getAbsolutePath()
        val aman = getAssets()

        val assetDirs = arrayOf("resources", "pipelines")
        for (dir in assetDirs) {
            try {
                extractDir(aman, fdir + "/" + dir, dir)
            } catch (e: Exception) {
                Log.e(TAG, "Failed to extract '" + dir + "': " + e.message)
            }
        }

        try {
            extractFile(aman, fdir + "/satdump_cfg.json", "satdump_cfg.json")
        } catch (e: Exception) {
            Log.e(TAG, "Failed to extract satdump_cfg.json: " + e.message)
        }

        return fdir
    }

    public fun get_plugins_directory(): String {
        return getApplicationInfo().nativeLibraryDir
    }

    public fun get_dpi(): Float {
        return getResources().getDisplayMetrics().density
    }

    fun showSoftInput() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.showSoftInput(editText, 0)
    }

    fun hideSoftInput() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.hideSoftInputFromWindow(editText!!.windowToken, 0)
    }

    fun pollUnicodeChar(): Int {
        return unicodeCharacterQueue.poll() ?: 0
    }

    // Called from the native render thread to expose the active ImGui InputText
    // state to the Android InputConnection layer.
    fun updateImGuiInputState(text: String, selectionStart: Int, selectionEnd: Int, cursor: Int) {
        editText?.imguiState = ImGuiInputState(text, selectionStart, selectionEnd, cursor)
    }

    fun getClipboardText(): String {
        return try {
            val clipboard = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
            val clip = clipboard.primaryClip
            if (clip == null || clip.itemCount == 0)
                ""
            else
                clip.getItemAt(0).coerceToText(this)?.toString() ?: ""
        } catch (e: Throwable) {
            Log.w(TAG, "Clipboard read failed: " + e.message)
            ""
        }
    }

    fun setClipboardText(text: String) {
        try {
            val clipboard = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
            clipboard.setPrimaryClip(ClipData.newPlainText("SatDump", text))
        } catch (e: Throwable) {
            Log.w(TAG, "Clipboard write failed: " + e.message)
        }
    }

    public fun extractFile(aman: AssetManager, local: String, rsrc: String): Int {
        Log.w(TAG, "Extracting '" + rsrc + "' -> '" + local + "'")
        try {
            val input = aman.open(rsrc)
            try {
                val output = FileOutputStream(local)
                try {
                    input.copyTo(output)
                } finally {
                    output.close()
                }
            } finally {
                input.close()
            }
        } catch (e: IOException) {
            Log.e(TAG, "Failed to extract file '" + rsrc + "': " + e.message)
            return -1
        }
        return 0
    }

    public fun extractDir(aman: AssetManager, local: String, rsrc: String): Int {
        val flist = aman.list(rsrc) ?: return 0
        if (flist.size == 0) return 0

        createIfDoesntExist(local)

        var count = 0
        for (fp in flist) {
            val lpath = local + "/" + fp
            val rpath = rsrc + "/" + fp

            val sublist = aman.list(rpath)
            if (sublist != null && sublist.size > 0) {
                extractDir(aman, lpath, rpath)
            } else {
                extractFile(aman, lpath, rpath)
            }
            count++
        }
        return count
    }

    public fun createIfDoesntExist(path: String) {
        val folder = File(path)
        var success = true
        if (!folder.exists()) {
            success = folder.mkdirs()
        }
        if (!success) {
            Log.e(TAG, "Could not create folder with path " + path)
        }
    }

    var select_file_result: String = ""
    public fun select_file() {
        val file_intent = Intent(Intent.ACTION_GET_CONTENT)
        file_intent.setType("*/*")
        file_intent.addCategory(Intent.CATEGORY_OPENABLE)
        val final_intent = Intent.createChooser(file_intent, "Select File")
        startActivityForResult(final_intent, 1)
    }

    public fun select_file_get(): String {
        val tmp = select_file_result
        select_file_result = ""
        return tmp
    }

    var select_directory_result: String = ""
    public fun select_directory() {
        val file_intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
        file_intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        file_intent.addCategory(Intent.CATEGORY_DEFAULT)
        val final_intent = Intent.createChooser(file_intent, "Select Directory")
        startActivityForResult(final_intent, 2)
    }

    public fun select_directory_get(): String {
        val tmp = select_directory_result
        select_directory_result = ""
        return tmp
    }

    public fun openURL(url: String) {
        val browserIntent = Intent(Intent.ACTION_VIEW, Uri.parse(url))
        startActivity(browserIntent)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)

        if (requestCode == 1) {
            if (resultCode == RESULT_OK)
                select_file_result = data.getFilePath(getApplicationContext())
            else if (resultCode == RESULT_CANCELED)
                select_file_result = "NO_PATH_SELECTED"
        }

        if (requestCode == 2) {
            if (resultCode == RESULT_OK)
                select_directory_result = data.getFilePathDir(getApplicationContext())
            else if (resultCode == RESULT_CANCELED)
                select_directory_result = "NO_PATH_SELECTED"
        }
    }
}