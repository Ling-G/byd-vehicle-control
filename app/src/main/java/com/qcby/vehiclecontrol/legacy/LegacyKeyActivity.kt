package com.qcby.vehiclecontrol.legacy

import android.app.Activity
import android.app.ActivityManager
import android.app.AlertDialog
import android.content.ContentValues
import android.content.Intent
import android.content.res.ColorStateList
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.provider.MediaStore
import android.text.Editable
import android.text.InputType
import android.text.TextWatcher
import android.text.method.PasswordTransformationMethod
import android.view.Gravity
import android.view.View
import android.view.WindowInsets
import android.view.WindowManager
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Spinner
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast
import android.window.OnBackInvokedDispatcher
import com.qcby.vehiclecontrol.SettingsStore
import com.qcby.vehiclecontrol.flasher.UsbFlasherPanel
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.util.Locale
import java.util.concurrent.Executors

class LegacyKeyActivity : Activity() {
    private val executor = Executors.newSingleThreadExecutor()
    private val main = Handler(Looper.getMainLooper())
    private lateinit var qrStartBtn: Button
    private lateinit var qrSaveBtn: Button
    private lateinit var qrCancelBtn: Button
    private lateinit var diagnosticButton: Button
    private lateinit var diagnosticText: TextView
    private lateinit var familyBadge: TextView
    private lateinit var qrStatus: TextView
    private lateinit var qrFrame: LinearLayout
    private lateinit var qrImage: ImageView
    private lateinit var phoneCandBox: LinearLayout
    private lateinit var modeLegacyBtn: Button
    private lateinit var modeDkBtn: Button
    private lateinit var legacyFieldsBox: LinearLayout
    private lateinit var dkFieldsBox: LinearLayout
    private lateinit var mac: EditText
    private lateinit var phone: EditText
    private lateinit var password: EditText
    private lateinit var phoneHelp: TextView
    private lateinit var passwordHelp: TextView
    private lateinit var showPassword: CheckBox
    private lateinit var bleOnly: Switch
    private lateinit var dkMac: EditText
    private lateinit var legacyAddrType: Spinner
    private lateinit var dkAddrType: Spinner
    private lateinit var dkSlot: EditText
    private lateinit var dkKeyInput: EditText
    private lateinit var dkKeyHelp: TextView
    private lateinit var showDkKey: CheckBox
    private lateinit var keyCacheHint: TextView
    private lateinit var clearKey: Button
    private lateinit var lanMode: Switch
    private lateinit var lanFields: LinearLayout
    private lateinit var ip: EditText
    private lateinit var lanCode: EditText
    private lateinit var boardMessage: TextView
    private lateinit var detect: Button
    private lateinit var write: Button
    private lateinit var tabFlasherBtn: Button
    private lateinit var tabKeySyncBtn: Button
    private lateinit var flasherContainer: LinearLayout
    private lateinit var keySyncContainer: LinearLayout
    private lateinit var setupScroll: ScrollView
    private lateinit var completion: LinearLayout
    private lateinit var completionMessage: TextView
    private var keyScrollY = 0
    private lateinit var flasherPanel: UsbFlasherPanel
    private var showingFlasher = true
    private var editingDkMode = false
    private var dkProtocol = 1
    private var dkExpireTime: Long? = null
    private var boardStatus: Esp32LegacyClient.Status? = null
    private var busy = false
    private var keyCacheBusy = true
    private var hasSavedLegacyKey = false
    private var hasSavedDkKey = false
    private var pendingScan: WatchQrMaterial? = null
    private var qrRunning = false
    private var currentQrBitmap: Bitmap? = null

    private val qrListener = object : WatchQrManager.Listener {
        override fun onStatus(message: String, error: Boolean) {
            main.post {
                if (isDestroyed || isFinishing) return@post
                qrRunning = WatchQrManager.isRunning()
                qrStatus.text = message
                qrStatus.setTextColor(if (error) ERROR else MUTED)
                if (qrRunning) {
                    qrStartBtn.text = "刷新二维码"
                    qrCancelBtn.visibility = View.VISIBLE
                }
                updateControls()
            }
        }

        override fun onQrReady(qrPayload: String, round: Int) {
            val bmp = try {
                QrCodeEncoder.renderBitmap(qrPayload, 760, 4)
            } catch (_: Throwable) {
                null
            }
            main.post {
                if (isDestroyed || isFinishing) return@post
                qrRunning = WatchQrManager.isRunning()
                if (!qrRunning) return@post
                if (bmp != null) {
                    currentQrBitmap = bmp
                    qrImage.setImageBitmap(bmp)
                    qrFrame.visibility = View.VISIBLE
                    qrSaveBtn.visibility = View.VISIBLE
                    qrStartBtn.text = "刷新二维码"
                    qrCancelBtn.visibility = View.VISIBLE
                } else {
                    qrStatus.text = "二维码生成失败，请重试。"
                    qrStatus.setTextColor(ERROR)
                }
                updateControls()
            }
        }

        override fun onSuccess(material: WatchQrMaterial) {
            main.post {
                if (isDestroyed || isFinishing) return@post
                qrRunning = false
                qrFrame.visibility = View.GONE
                qrSaveBtn.visibility = View.GONE
                currentQrBitmap = null
                applyScannedMaterial(material)
                updateControls()
            }
        }

        override fun onStopped() {
            main.post {
                if (isDestroyed || isFinishing) return@post
                qrRunning = false
                updateControls()
            }
        }
    }

    private class BoardSelection(val target: Esp32LegacyClient.Target, val code: String?)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE)
        val root = column().apply {
            setBackgroundColor(BACKGROUND)
            isFocusableInTouchMode = true
            importantForAutofill = View.IMPORTANT_FOR_AUTOFILL_NO_EXCLUDE_DESCENDANTS
        }
        if (Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false)
            root.setOnApplyWindowInsetsListener { view, insets ->
                val bars = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                val keyboard = insets.getInsets(WindowInsets.Type.ime())
                view.setPadding(bars.left, bars.top, bars.right, maxOf(bars.bottom, keyboard.bottom))
                WindowInsets.CONSUMED
            }
        }
        val header = column().apply {
            setPadding(dp(16), dp(16), dp(16), dp(8))
            addView(label("车控配网助手", 24, TEXT, true))
            add(this, label("ESP32 USB 刷机配网 · 比亚迪蓝牙钥匙同步", 14, MUTED), 4)
            val tabRow = LinearLayout(this@LegacyKeyActivity).apply {
                orientation = LinearLayout.HORIZONTAL
            }
            tabFlasherBtn = button("USB 刷机与配网", true) { switchTab(true) }
            tabKeySyncBtn = button("扫码写钥匙", false) { switchTab(false) }
            tabRow.addView(tabFlasherBtn, LinearLayout.LayoutParams(0, -2, 1f))
            tabRow.addView(tabKeySyncBtn, LinearLayout.LayoutParams(0, -2, 1f).apply { leftMargin = dp(8) })
            add(this, tabRow, 10)
        }
        root.addView(header)
        val content = column().apply { setPadding(dp(16), dp(8), dp(16), dp(28)) }
        setupScroll = ScrollView(this).apply {
            isFillViewport = true
            addView(content)
        }
        root.addView(setupScroll, LinearLayout.LayoutParams(-1, 0, 1f))

        flasherContainer = column()
        flasherPanel = UsbFlasherPanel(this) { provisionedIp, provisionedCode, provisionedBleOnly ->
            applyProvisionedBoard(provisionedIp, provisionedCode, provisionedBleOnly)
        }
        flasherContainer.addView(flasherPanel.rootView)
        content.addView(flasherContainer)

        keySyncContainer = column()
        buildQrCard(keySyncContainer)
        buildKeyCard(keySyncContainer)
        buildBoardCard(keySyncContainer)
        content.addView(keySyncContainer)
        completion = column().apply {
            visibility = View.GONE
            isFocusableInTouchMode = true
        }
        content.addView(completion)
        switchTab(true)
        setContentView(root)
        if (Build.VERSION.SDK_INT >= 33) {
            onBackInvokedDispatcher.registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT, ::handleBack
            )
        }
        root.requestFocus()
        watchEdits(mac, phone, password, dkMac, dkSlot) { updateControls() }
        watchEdits(dkKeyInput) {
            // Scans and cache loads set their metadata after replacing the text.
            // A manual replacement must not inherit a previous key's expiry.
            dkProtocol = 1
            dkExpireTime = null
            updateControls()
        }
        watchEdits(lanCode) { resetBoardStatus() }
        watchEdits(ip) {
            if (lanCode.length() == 0) resetBoardStatus() else lanCode.text.clear()
        }
        updateControls()
        loadLegacyKey()
        runWork("正在读取局域网设置…", "无法读取已保存的 LAN 口令，请重新输入。",
            { SettingsStore.readLegacyLan(applicationContext) }) { saved ->
            ip.setText(saved.ip())
            lanCode.setText(saved.code())
            resetBoardStatus()
        }
    }

    private fun buildQrCard(content: LinearLayout) {
        val panel = card(content, "官方比亚迪 App 扫码获取钥匙")
        add(panel, label("仅限车主账号扫码，授权账号不支持。", 15, ACCENT, true), 10)
        add(panel, label("请先在比亚迪官方 App 中切换到车主账号，再扫码确认。使用同一部手机时，可先保存二维码，再从相册识别。", 13, MUTED), 6)
        qrStatus = label("尚未开始扫码。", 14, MUTED)
        add(panel, qrStatus, 10)
        familyBadge = label("", 14, ACCENT, true).apply {
            visibility = View.GONE
            setOnClickListener {
                diagnosticText.visibility = if (diagnosticText.visibility == View.VISIBLE) View.GONE else View.VISIBLE
            }
        }
        add(panel, familyBadge, 6)
        diagnosticText = label("", 12, MUTED).apply { visibility = View.GONE }
        add(panel, diagnosticText, 4)
        diagnosticButton = button("复制脱敏协议诊断信息") {
            getSystemService(android.content.ClipboardManager::class.java)
                .setPrimaryClip(android.content.ClipData.newPlainText("脱敏协议诊断", diagnosticText.text))
            Toast.makeText(this, "已复制脱敏诊断信息", Toast.LENGTH_SHORT).show()
        }.apply { visibility = View.GONE }
        add(panel, diagnosticButton, 4)

        qrFrame = column().apply {
            visibility = View.GONE
            gravity = Gravity.CENTER_HORIZONTAL
            background = shape(Color.WHITE, 0, 14)
            setPadding(dp(14), dp(14), dp(14), dp(14))
        }
        qrImage = ImageView(this).apply {
            scaleType = ImageView.ScaleType.FIT_CENTER
            adjustViewBounds = true
            contentDescription = "比亚迪手表授权二维码"
        }
        qrFrame.addView(qrImage, LinearLayout.LayoutParams(dp(228), dp(228)))
        add(panel, qrFrame, 12)

        val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        qrStartBtn = button("生成授权二维码", true) { startWatchQr() }
        qrCancelBtn = button("取消") { cancelWatchQr() }.apply { visibility = View.GONE }
        row.addView(qrStartBtn, LinearLayout.LayoutParams(0, -2, 1f))
        row.addView(qrCancelBtn, LinearLayout.LayoutParams(-2, -2).apply { leftMargin = dp(10) })
        add(panel, row, 12)

        qrSaveBtn = button("保存二维码到相册") { saveQrToGallery() }.apply { visibility = View.GONE }
        add(panel, qrSaveBtn, 8)
    }

    override fun onStart() {
        super.onStart()
        flasherPanel.onStart()
        qrRunning = WatchQrManager.isRunning()
        WatchQrManager.attach(applicationContext, qrListener)
        updateControls()
    }

    override fun onResume() {
        super.onResume()
        setTaskExcludedFromRecents(false)
    }

    override fun onStop() {
        flasherPanel.onStop()
        WatchQrManager.detach(qrListener)
        super.onStop()
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (flasherPanel.handleActivityResult(requestCode, resultCode, data)) return
        super.onActivityResult(requestCode, resultCode, data)
    }

    private fun switchTab(showFlasher: Boolean) {
        if (!showFlasher && flasherPanel.isFlashing()) {
            Toast.makeText(this, "正在刷入固件，请等待刷写完成后再切换页面。", Toast.LENGTH_SHORT).show()
            return
        }
        val leavingCompletion = completion.visibility == View.VISIBLE
        completion.visibility = View.GONE
        showingFlasher = showFlasher
        flasherContainer.visibility = if (showFlasher) View.VISIBLE else View.GONE
        keySyncContainer.visibility = if (showFlasher) View.GONE else View.VISIBLE
        styleTabButton(tabFlasherBtn, showFlasher)
        styleTabButton(tabKeySyncBtn, !showFlasher)
        if (leavingCompletion) {
            completion.removeAllViews()
            setupScroll.post { setupScroll.scrollTo(0, if (showFlasher) 0 else keyScrollY) }
        }
    }

    private fun styleTabButton(btn: Button, selected: Boolean) {
        btn.setTextColor(if (selected) BACKGROUND else TEXT)
        btn.background = RippleDrawable(
            ColorStateList.valueOf(0x30FFFFFF),
            shape(if (selected) ACCENT else PANEL, if (selected) 0 else EDGE, 13),
            shape(Color.WHITE, 0, 13)
        )
    }

    private fun applyProvisionedBoard(provisionedIp: String?, provisionedCode: String?, provisionedBleOnly: Boolean?) {
        switchTab(false)
        if (!provisionedIp.isNullOrEmpty()) {
            lanMode.isChecked = true
            ip.setText(provisionedIp)
            lanCode.setText(provisionedCode.orEmpty())
            if (provisionedBleOnly != null) {
                bleOnly.isChecked = provisionedBleOnly
            }
            showMessage("已自动带入 USB 配网结果（$provisionedIp），请扫码或核对钥匙后一键写入。")
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        handleBack()
    }

    private fun handleBack() {
        if (flasherPanel.isFlashing()) {
            Toast.makeText(this, "正在刷入固件，请勿退出应用。", Toast.LENGTH_SHORT).show()
        } else if (completion.visibility == View.VISIBLE) {
            switchTab(false)
        } else if (WatchQrManager.isRunning()) {
            cancelWatchQr()
        } else {
            moveTaskToBack(true)
        }
    }

    private fun setTaskExcludedFromRecents(hidden: Boolean) {
        val manager = getSystemService(ActivityManager::class.java) ?: return
        try {
            for (task in manager.appTasks) {
                if (task.taskInfo.id == taskId) {
                    task.setExcludeFromRecents(hidden)
                    break
                }
            }
        } catch (_: Throwable) {
            // ignore
        }
    }

    private fun startWatchQr() {
        qrRunning = true
        qrStartBtn.text = "刷新二维码"
        qrCancelBtn.visibility = View.VISIBLE
        qrStatus.setTextColor(MUTED)
        familyBadge.visibility = View.GONE
        diagnosticButton.visibility = View.GONE
        diagnosticText.visibility = View.GONE
        diagnosticText.text = ""
        qrStatus.text = "正在准备授权二维码…"
        updateControls()
        WatchQrManager.attach(applicationContext, qrListener)
        WatchQrManager.startFresh(applicationContext)
    }

    private fun cancelWatchQr() {
        WatchQrManager.cancel(applicationContext)
        qrRunning = false
        qrFrame.visibility = View.GONE
        qrSaveBtn.visibility = View.GONE
        qrCancelBtn.visibility = View.GONE
        currentQrBitmap = null
        qrStartBtn.text = "生成授权二维码"
        qrStatus.text = "已取消扫码。"
        qrStatus.setTextColor(MUTED)
        updateControls()
    }

    private fun applyScannedMaterial(material: WatchQrMaterial) {
        if (keyCacheBusy) {
            pendingScan = material
            return
        }
        qrCancelBtn.visibility = View.GONE
        qrStartBtn.text = "重新扫码获取"
        val title = when (material.keyFamily) {
            "legacy" -> "老钥匙 (Legacy)"
            "dk" -> "新钥匙 (DK)"
            "dk_unissued" -> "新钥匙未下发"
            "conflict" -> "钥匙资料冲突"
            else -> "未知钥匙类型"
        }
        familyBadge.text = "$title · 点击展开或收起诊断"
        diagnosticText.text = material.diagnosticsJson
        diagnosticText.visibility = View.GONE
        diagnosticButton.visibility = if (material.diagnosticsJson.isEmpty()) View.GONE else View.VISIBLE
        familyBadge.visibility = diagnosticButton.visibility
        if (material.keyFamily == "dk") {
            setKeyMode(true)
            dkMac.setText(material.carMac)
            if (material.keySlot != null) dkSlot.setText(material.keySlot.toString()) else dkSlot.text.clear()
            dkKeyInput.setText(material.dkHex)
            dkProtocol = material.protocol ?: 1
            dkExpireTime = material.expireTime
            if (material.carMac.isNotEmpty() && material.dkHex.isNotEmpty() && material.keySlot != null) {
                saveDkKey(
                    SettingsStore.DkKeyCache(
                        dkMac.text.toString(),
                        dkAddrType.selectedItemPosition.coerceIn(0, 2) - 1,
                        material.keySlot,
                        dkKeyInput.text.toString().trim().lowercase(Locale.ROOT),
                        dkProtocol,
                        dkExpireTime ?: 0L
                    )
                )
            }
            qrStatus.text = buildString {
                append("扫码成功！已自动识别为新钥匙 DK（${material.dkHexLen / 2} 字节 / ${material.dkHexLen} hex）")
                append("\n车机 MAC：${material.carMac.ifEmpty { "未返回" }}")
                append("\n密钥槽位：${material.keySlot ?: "⚠ 云端未返回，请在下方补填 0–255"}")
                material.expireTime?.let {
                    append("\n有效期至：${java.text.DateFormat.getDateTimeInstance().format(java.util.Date(it))}")
                }
                append(if (material.carMac.isEmpty() || material.keySlot == null) "\n资料不完整，请补齐后再写入。" else "\n请核对车机地址和槽位后写入。")
            }
            qrStatus.setTextColor(if (material.keySlot != null && material.carMac.isNotEmpty()) ACCENT else ERROR)
            updateControls()
            return
        }
        if (material.keyFamily != "legacy") {
            listOf(mac, phone, password, dkMac, dkSlot, dkKeyInput).forEach { it.text.clear() }
            dkProtocol = 1
            dkExpireTime = null
            renderPhoneCandidates(emptyList())
            qrStatus.text = when (material.keyFamily) {
                "conflict" -> "检测到相互冲突的钥匙资料，已停止回填。请确认车辆后重新扫码。"
                "dk_unissued" -> "检测到新钥匙车型，但云端暂未下发蓝牙钥匙，请先在比亚迪官方 App 的蓝牙钥匙/授权详情中开启授权后重试"
                else -> "云端未返回可识别的蓝牙钥匙资料，请确认授权后重试。"
            }
            qrStatus.setTextColor(ERROR)
            return
        }
        setKeyMode(false)
        mac.setText(material.carMac)
        password.setText(material.password28Hex)
        phone.setText(material.ownerPhone)
        if (material.carMac.isNotEmpty() && LegacyKeyConfig.validPhone(material.ownerPhone) &&
            LegacyKeyConfig.validPassword(material.password28Hex)) {
            saveLegacyKey(SettingsStore.LegacyKeyCache(
                material.carMac, material.ownerPhone, material.password28Hex, bleOnly.isChecked,
                legacyAddrType.selectedItemPosition.coerceIn(0, 2) - 1
            ))
        }
        renderPhoneCandidates(material.phoneCandidates)

        val summary = when {
            material.ownerPhone.isEmpty() || material.carMac.isEmpty() ->
                "扫码资料不完整，请补齐车机 MAC 和车主手机号再写入。"
            else ->
                "扫码成功，已自动回填车机 MAC、车主手机号与 28 位蓝牙密码！可直接向下核对并一键写入 ESP32。"
        }
        qrStatus.text = summary
        qrStatus.setTextColor(if (material.password28Hex.isEmpty()) ERROR else ACCENT)
    }

    private fun setKeyMode(dk: Boolean) {
        editingDkMode = dk
        styleTabButton(modeLegacyBtn, !dk)
        styleTabButton(modeDkBtn, dk)
        legacyFieldsBox.visibility = if (dk) View.GONE else View.VISIBLE
        dkFieldsBox.visibility = if (dk) View.VISIBLE else View.GONE
        write.text = if (dk) "写入并核对 DK 新钥匙" else "写入并核对老钥匙"
        updateControls()
    }

    private fun loadLegacyKey() {
        val context = applicationContext
        keyCacheExecutor.execute {
            val savedLegacy = SettingsStore.readLegacyKey(context)
            val savedDk = SettingsStore.readDkKey(context)
            main.post {
                if (isDestroyed || isFinishing) return@post
                hasSavedLegacyKey = savedLegacy.isPresent()
                hasSavedDkKey = savedDk.isPresent()
                if (hasSavedLegacyKey) {
                    if (pendingScan == null) {
                        mac.setText(savedLegacy.mac())
                        password.setText(savedLegacy.password())
                    }
                    phone.setText(savedLegacy.phone())
                    bleOnly.isChecked = savedLegacy.bleOnly()
                    legacyAddrType.setSelection(addressPosition(savedLegacy.addrType()))
                }
                if (hasSavedDkKey && pendingScan == null) {
                    dkMac.setText(savedDk.mac())
                    dkAddrType.setSelection(addressPosition(savedDk.addrType()))
                    if (savedDk.keySlot() in 0..255) dkSlot.setText(savedDk.keySlot().toString())
                    dkKeyInput.setText(savedDk.dkHex())
                    dkProtocol = savedDk.protocol().takeIf { it in 0..255 } ?: 1
                    dkExpireTime = savedDk.expireTime().takeIf { it > 0L }
                }
                if (hasSavedDkKey && !hasSavedLegacyKey && pendingScan == null) {
                    setKeyMode(true)
                    showKeyCacheHint("已自动加载本机加密保存的新钥匙（DK），可重新扫码覆盖或点击清除。")
                } else if (hasSavedLegacyKey) {
                    showKeyCacheHint("已自动加载本机加密保存的老钥匙，可重新扫码覆盖或点击清除。")
                }
                finishKeyCacheWork()
            }
        }
    }

    private fun saveLegacyKey(key: SettingsStore.LegacyKeyCache) {
        val context = applicationContext
        keyCacheExecutor.execute {
            val saved = SettingsStore.saveLegacyKey(context, key.mac(), key.phone(), key.password(), key.bleOnly(), key.addrType())
            main.post {
                if (isDestroyed || isFinishing) return@post
                if (saved) hasSavedLegacyKey = true
                showKeyCacheHint(if (saved) "老钥匙已加密保存到本机。" else "本次老钥匙未能加密保存到本机。")
                updateControls()
            }
        }
    }

    private fun saveDkKey(key: SettingsStore.DkKeyCache) {
        val context = applicationContext
        keyCacheExecutor.execute {
            val saved = SettingsStore.saveDkKey(
                context, key.mac(), key.addrType(), key.keySlot(), key.dkHex(), key.protocol(), key.expireTime()
            )
            main.post {
                if (isDestroyed || isFinishing) return@post
                if (saved) hasSavedDkKey = true
                showKeyCacheHint(if (saved) "新钥匙（DK）已加密保存到本机。" else "本次新钥匙未能加密保存到本机。")
                updateControls()
            }
        }
    }

    private fun confirmClearLegacyKey() {
        AlertDialog.Builder(this)
            .setTitle("清除本地保存的钥匙")
            .setMessage("仅清除手机本机保存的老钥匙与新钥匙（DK）缓存，不影响已写入 ESP32 开发板的钥匙。确定清除？")
            .setNegativeButton("取消", null)
            .setPositiveButton("清除") { _, _ ->
                keyCacheBusy = true
                updateControls()
                val context = applicationContext
                keyCacheExecutor.execute {
                    val cleared = try {
                        SettingsStore.clearLegacyKey(context)
                        true
                    } catch (_: RuntimeException) {
                        false
                    }
                    main.post {
                        if (isDestroyed || isFinishing) return@post
                        if (cleared) {
                            hasSavedLegacyKey = false
                            hasSavedDkKey = false
                            dkExpireTime = null
                            dkProtocol = 1
                            listOf(mac, phone, password, dkMac, dkSlot, dkKeyInput).forEach { it.text.clear() }
                            dkAddrType.setSelection(0)
                            legacyAddrType.setSelection(0)
                            showPassword.isChecked = false
                            showDkKey.isChecked = false
                            bleOnly.isChecked = false
                            renderPhoneCandidates(emptyList())
                            showKeyCacheHint("已清除本机保存的钥匙缓存。")
                            Toast.makeText(this, "已清除本机保存的钥匙缓存", Toast.LENGTH_SHORT).show()
                        } else {
                            showKeyCacheHint("无法清除本机保存的钥匙，请重试。")
                        }
                        finishKeyCacheWork()
                    }
                }
            }
            .show()
    }

    private fun finishKeyCacheWork() {
        keyCacheBusy = false
        val scan = pendingScan
        pendingScan = null
        scan?.let(::applyScannedMaterial)
        updateControls()
    }

    private fun showKeyCacheHint(message: String) {
        keyCacheHint.text = message
        keyCacheHint.visibility = View.VISIBLE
    }

    private fun renderPhoneCandidates(candidates: List<String>) {
        phoneCandBox.removeAllViews()
        if (candidates.isEmpty()) {
            phoneCandBox.visibility = View.GONE
            return
        }
        phoneCandBox.visibility = View.VISIBLE
        phoneCandBox.addView(label("扫码候选手机号（点击选用）：", 13, MUTED))
        val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        candidates.take(3).forEachIndexed { idx, num ->
            val masked = if (num.length == 11) num.take(3) + "****" + num.takeLast(4) else num
            val chip = button(masked) { phone.setText(num) }
            row.addView(chip, LinearLayout.LayoutParams(-2, -2).apply {
                if (idx > 0) leftMargin = dp(8)
            })
        }
        add(phoneCandBox, row, 6)
    }

    private fun saveQrToGallery() {
        val bmp = currentQrBitmap ?: return
        val name = "qcby_watch_qr_${System.currentTimeMillis()}.png"
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                val values = ContentValues().apply {
                    put(MediaStore.Images.Media.DISPLAY_NAME, name)
                    put(MediaStore.Images.Media.MIME_TYPE, "image/png")
                    put(MediaStore.Images.Media.RELATIVE_PATH, Environment.DIRECTORY_PICTURES + "/QCBY")
                    put(MediaStore.Images.Media.IS_PENDING, 1)
                }
                val uri = contentResolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values)
                    ?: throw IOException("无法创建相册图片")
                contentResolver.openOutputStream(uri)?.use { out ->
                    if (!bmp.compress(Bitmap.CompressFormat.PNG, 100, out)) throw IOException("PNG 编码失败")
                } ?: throw IOException("无法写入相册")
                values.clear()
                values.put(MediaStore.Images.Media.IS_PENDING, 0)
                contentResolver.update(uri, values, null, null)
                Toast.makeText(this, "二维码已保存到相册 Pictures/QCBY", Toast.LENGTH_SHORT).show()
            } else {
                val dir = getExternalFilesDir(Environment.DIRECTORY_PICTURES) ?: cacheDir
                val file = File(dir, name)
                FileOutputStream(file).use { out ->
                    if (!bmp.compress(Bitmap.CompressFormat.PNG, 100, out)) throw IOException("PNG 编码失败")
                }
                Toast.makeText(this, "二维码已保存：${file.name}", Toast.LENGTH_SHORT).show()
            }
        } catch (t: Throwable) {
            Toast.makeText(this, "保存失败：${t.message ?: "存储不可用"}", Toast.LENGTH_SHORT).show()
        }
    }

    private fun buildKeyCard(content: LinearLayout) {
        val panel = card(content, "核对蓝牙钥匙资料")
        add(panel, label("可由上方扫码自动识别老钥匙或新钥匙（DK）并回填，也可手动切换补填。", 14, MUTED), 8)
        val modeRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        modeLegacyBtn = button("老钥匙 (Legacy)", true) { setKeyMode(false) }
        modeDkBtn = button("新钥匙 (DK)", false) { setKeyMode(true) }
        modeRow.addView(modeLegacyBtn, LinearLayout.LayoutParams(0, -2, 1f))
        modeRow.addView(modeDkBtn, LinearLayout.LayoutParams(0, -2, 1f).apply { leftMargin = dp(8) })
        add(panel, modeRow, 10)
        keyCacheHint = label("", 13, MUTED).apply {
            visibility = View.GONE
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        add(panel, keyCacheHint, 6)

        legacyFieldsBox = column()
        add(panel, legacyFieldsBox, 0)
        mac = field(legacyFieldsBox, "车机 MAC", "12 位十六进制，可带冒号", InputType.TYPE_CLASS_TEXT)
        mac.setOnFocusChangeListener { _, focused ->
            if (!focused) LegacyKeyConfig.normalizeMac(mac.text.toString())?.let { mac.setText(it) }
        }
        legacyAddrType = addressSelector(legacyFieldsBox)
        phone = field(legacyFieldsBox, "车主手机号", "11 位数字", InputType.TYPE_CLASS_NUMBER)
        phoneCandBox = column().apply { visibility = View.GONE }
        add(legacyFieldsBox, phoneCandBox, 6)
        phoneHelp = label("请补填车主 11 位手机号", 13, ERROR)
        add(legacyFieldsBox, phoneHelp, 6)
        password = field(legacyFieldsBox, "蓝牙密码", "28 位十六进制", SECRET_INPUT)
        passwordHelp = label("", 13, MUTED)
        add(legacyFieldsBox, passwordHelp, 6)
        showPassword = CheckBox(this).apply {
            text = "显示蓝牙密码"
            setTextColor(TEXT)
            buttonTintList = ColorStateList.valueOf(ACCENT)
            setOnCheckedChangeListener { _, show ->
                password.transformationMethod = if (show) null else PasswordTransformationMethod.getInstance()
                password.setSelection(password.text.length)
            }
        }
        add(legacyFieldsBox, showPassword, 4)
        bleOnly = Switch(this).apply {
            text = "蓝牙优先 + 4G 兜底"
            setTextColor(TEXT)
            setOnCheckedChangeListener { _, only -> text = if (only) "仅蓝牙" else "蓝牙优先 + 4G 兜底" }
        }
        add(legacyFieldsBox, bleOnly, 8)

        dkFieldsBox = column().apply { visibility = View.GONE }
        add(panel, dkFieldsBox, 0)
        dkMac = field(dkFieldsBox, "车机 MAC（DK）", "12 位十六进制，可带冒号", InputType.TYPE_CLASS_TEXT)
        dkMac.setOnFocusChangeListener { _, focused ->
            if (!focused) LegacyKeyConfig.normalizeMac(dkMac.text.toString())?.let { dkMac.setText(it) }
        }
        dkAddrType = addressSelector(dkFieldsBox)

        dkSlot = field(dkFieldsBox, "密钥槽位（Key Slot）", "0–255", InputType.TYPE_CLASS_NUMBER)
        dkKeyInput = field(dkFieldsBox, "DK 密钥（十六进制）", "2–64 位偶数长度十六进制", SECRET_INPUT)
        dkKeyHelp = label("", 13, MUTED)
        add(dkFieldsBox, dkKeyHelp, 6)
        showDkKey = CheckBox(this).apply {
            text = "显示 DK 密钥"
            setTextColor(TEXT)
            buttonTintList = ColorStateList.valueOf(ACCENT)
            setOnCheckedChangeListener { _, show ->
                dkKeyInput.transformationMethod = if (show) null else PasswordTransformationMethod.getInstance()
                dkKeyInput.setSelection(dkKeyInput.text.length)
            }
        }
        add(dkFieldsBox, showDkKey, 4)

        clearKey = button("清除本地保存的钥匙", action = ::confirmClearLegacyKey)
        add(panel, clearKey, 8)
    }

    private fun buildBoardCard(content: LinearLayout) {
        val panel = card(content, "一键推送到 ESP32 开发板")
        lanMode = Switch(this).apply {
            text = "开发板热点（192.168.4.1）"
            setTextColor(TEXT)
            setOnCheckedChangeListener { _, localNetwork ->
                text = if (localNetwork) "局域网 IP" else "开发板热点（192.168.4.1）"
                lanFields.visibility = if (localNetwork) View.VISIBLE else View.GONE
                resetBoardStatus()
            }
        }
        add(panel, lanMode, 9)
        lanFields = column().apply { visibility = View.GONE }
        add(panel, lanFields, 0)
        ip = field(lanFields, "开发板 IPv4", "192.168.1.135", InputType.TYPE_CLASS_PHONE)
        ip.setText("192.168.1.135")
        lanCode = field(lanFields, "LAN 口令", "开发板管理页显示的口令", SECRET_INPUT)
        add(lanFields, label("连接成功后加密保存 LAN 口令。", 13, MUTED), 6)
        detect = button("检测板子状态") {
            val selection = selection() ?: return@button
            withBoard(selection, "正在检查开发板状态…", Esp32LegacyClient::status) { status, saved ->
                showBoardStatus(status, storageNotice = saved)
            }
        }
        add(panel, detect, 12)
        add(panel, label("写入校验需 v2.3.0 或更新固件。", 13, MUTED), 8)
        boardMessage = label("尚未检测开发板。", 14, MUTED).apply {
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        add(panel, boardMessage, 10)
        write = button("一键写入并验证", true) { writeKey() }
        add(panel, write, 12)
    }

    private fun addressPosition(type: Int) = if (type in 0..1) type + 1 else 0

    private fun addressSelector(parent: LinearLayout): Spinner {
        add(parent, label("车机地址类型", 13, MUTED), 12)
        val selector = Spinner(this).apply {
            adapter = object : ArrayAdapter<String>(
                this@LegacyKeyActivity,
                android.R.layout.simple_spinner_dropdown_item,
                listOf("沿用板上同一车机的设置", "公开（Public）", "随机（Random）")
            ) {
                override fun getView(position: Int, convertView: View?, parent: android.view.ViewGroup): View {
                    return super.getView(position, convertView, parent).also { view ->
                        (view as? TextView)?.setTextColor(TEXT)
                    }
                }
            }
            background = shape(BACKGROUND, EDGE, 13)
            minimumHeight = dp(48)
            setPadding(dp(12), dp(8), dp(12), dp(8))
        }
        add(parent, selector, 6)
        add(parent, label("首次写入或更换车机时默认 Public。扫码会保留你的选择。", 12, MUTED), 4)
        return selector
    }

    private fun selection(): BoardSelection? = try {
        if (lanMode.isChecked) {
            val code = lanCode.text.toString()
            BoardSelection(Esp32LegacyClient.Target.lan(ip.text.toString().trim(), code), code)
        } else {
            BoardSelection(Esp32LegacyClient.Target.hotspot(), null)
        }
    } catch (error: IllegalArgumentException) {
        showMessage(error.message.orEmpty(), true)
        null
    }

    private fun writeKey() {
        val selected = selection() ?: return
        if (editingDkMode) {
            val slotInt = dkSlot.text.toString().trim().toIntOrNull()
            if (slotInt == null || slotInt !in 0..255) {
                showMessage("请输入 0–255 之间的密钥槽位（Key Slot）。", true)
                return
            }
            val addrType = dkAddrType.selectedItemPosition.coerceIn(0, 2) - 1
            val dkCfg = try {
                Esp32LegacyClient.DkConfig.fromInput(
                    dkMac.text.toString(), addrType, slotInt, dkKeyInput.text.toString(), dkProtocol, dkExpireTime
                )
            } catch (e: IllegalArgumentException) {
                showMessage(e.message.orEmpty(), true)
                return
            }
            dkMac.setText(dkCfg.carMac)
            val cache = SettingsStore.DkKeyCache(
                dkCfg.carMac, dkCfg.carAddrType, dkCfg.keySlot, dkCfg.dkHex, dkCfg.protocol, dkCfg.expireTime ?: 0L
            )
            withBoard(selected, "正在写入新钥匙（DK）到开发板…", { client ->
                val result = client.writeDkConfig(dkCfg)
                saveDkKey(cache)
                result
            }) { dkStatus, saved ->
                val address = if (dkStatus.carAddrType == 1) "Random" else "Public"
                showMessage(
                    listOf(
                        "DK 已保存并核对，已启用 · 槽位 ${dkStatus.keySlot} · ${dkStatus.dkLen} 字节 · ${if (dkStatus.carAddrType == 1) "Random" else "Public"}。",
                        "尚未测试本次车机鉴权，未发送控车指令。请到车旁确认实际控车效果。",
                        saved
                    ).filter { it.isNotEmpty() }.joinToString("\n")
                )
                showKeyCompletion(selected.target.ip, "新钥匙（DK） · 槽位 ${dkStatus.keySlot} · $address", saved)
            }
            return
        }
        val mode = if (bleOnly.isChecked) LegacyMode.BLE_ONLY else LegacyMode.BLE_FIRST
        val keyPhone = phone.text.toString()
        val keyPassword = password.text.toString()
        val key = LegacyKeyConfig.fromInput(mac.text.toString(), keyPhone, keyPassword, mode, legacyAddrType.selectedItemPosition.coerceIn(0, 2) - 1)
        val cache = SettingsStore.LegacyKeyCache(key.mac, keyPhone, keyPassword.uppercase(Locale.ROOT),
            key.mode == LegacyMode.BLE_ONLY, key.addrType)
        mac.setText(key.mac)
        withBoard(selected, "正在写入并核对老钥匙…", { client ->
            val result = client.write(key)
            if (result !is Esp32LegacyClient.WriteResult.Verified)
                throw Esp32LegacyClient.BoardError("老钥匙算法尚未就绪，请检查固件版本。")
            val verified = result.status
            saveLegacyKey(cache)
            verified
        }) { status, saved ->
            val address = if (status.carAddrType == 1) "Random" else "Public"
            showBoardStatus(status, "老钥匙已保存并核对，已启用 · $address。尚未测试本次车机鉴权，未发送控车指令。", saved)
            showKeyCompletion(selected.target.ip, "老钥匙（Legacy） · $address", saved)
        }
    }

    private fun showKeyCompletion(boardIp: String, key: String, notice: String) {
        keyScrollY = setupScroll.scrollY
        getSystemService(InputMethodManager::class.java)?.hideSoftInputFromWindow(setupScroll.windowToken, 0)
        completion.removeAllViews()
        val success = 0xff60dfb5.toInt()
        val summary = column().apply {
            background = shape(PANEL, EDGE, 20)
            setPadding(dp(18), dp(18), dp(18), dp(18))
            addView(label("✓  配置完成", 24, success, true))
            add(this, label(key, 15, TEXT, true), 8)
            add(this, label("开发板已保存、核对并启用钥匙。助手未发送控车指令，请到车旁确认实际门锁状态。", 14, MUTED), 6)
            if (notice.isNotEmpty()) add(this, label(notice, 14, ACCENT), 8)
        }
        add(completion, summary, 8)
        val guide = card(completion, "带上开发板，去车旁测试")
        fun instruction(title: String, body: String) {
            add(guide, label(title, 16, ACCENT, true), 16)
            add(guide, label(body, 14, TEXT).apply { setLineSpacing(dp(3).toFloat(), 1f) }, 5)
        }
        val hotspot = Esp32LegacyClient.Target.HOTSPOT_IP
        instruction("1  给开发板供电，连接管理页",
            "停车熄火，随身带好实体钥匙。手机连接名称以 QCBY- 开头的热点，打开 $hotspot。默认长按 BOOT 3 秒切换 Wi-Fi。若改过按键或不确定功能，请用 USB 配网的「重新扫描」开启 Wi-Fi。")
        instruction("2  先手动测试解锁和锁车",
            "在「总览」点「解锁车门」，拉门确认。关好车门再点「锁车」，现场确认门已锁好。")
        instruction("3  再测试靠近和远离",
            "在「蓝牙」中配对手机，按需开启自动解锁和锁车并保存。先用「仅记录演练」走远再靠近，核对日志后关闭演练再实测。离车前确认已锁车。")
        if (boardIp != hotspot) {
            add(guide, label("离开当前局域网前，请记好开发板热点密码。", 13, MUTED), 12)
        }
        add(completion, button("打开开发板管理页 ↗", true) { openBoardPage(boardIp) }, 14)
        if (boardIp != hotspot) {
            add(completion, label("当前局域网地址 $boardIp", 13, MUTED).apply { gravity = Gravity.CENTER }, 5)
            add(completion, button("已连接开发板热点，打开 $hotspot") { openBoardPage(hotspot) }, 10)
        }
        completionMessage = label("", 14, MUTED).apply {
            visibility = View.GONE
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        add(completion, completionMessage, 8)
        add(completion, button("返回钥匙设置") { switchTab(false) }, 10)
        keySyncContainer.visibility = View.GONE
        completion.visibility = View.VISIBLE
        completion.requestFocus()
        setupScroll.post { if (completion.visibility == View.VISIBLE) setupScroll.scrollTo(0, 0) }
    }

    private fun openBoardPage(boardIp: String) {
        try {
            startActivity(Intent(Intent.ACTION_VIEW, Uri.parse("http://$boardIp/")))
        } catch (_: android.content.ActivityNotFoundException) {
            Toast.makeText(this, "请用浏览器打开 http://$boardIp/", Toast.LENGTH_LONG).show()
        }
    }

    private fun <T> withBoard(
        selected: BoardSelection,
        progress: String,
        task: (Esp32LegacyClient) -> T,
        complete: (T, String) -> Unit
    ) = runWork(progress, "与开发板通信失败，请检查网络连接。", {
        val result = task(Esp32LegacyClient(selected.target))
        var notice = ""
        if (selected.code != null && !Thread.currentThread().isInterrupted) {
            try {
                SettingsStore.saveLegacyLan(applicationContext, selected.target.ip, selected.code)
            } catch (_: IOException) {
                notice = "本次操作已完成，LAN 口令未能保存。"
            }
        }
        result to notice
    }) { (result, notice) -> complete(result, notice) }

    private fun <T> runWork(progress: String, ioMessage: String, task: () -> T, complete: (T) -> Unit) {
        busy = true
        showMessage(progress)
        updateControls()
        executor.execute {
            val result = try {
                Result.success(task())
            } catch (error: Esp32LegacyClient.BoardError) {
                Result.failure(error)
            } catch (_: IOException) {
                Result.failure(Esp32LegacyClient.BoardError(ioMessage))
            } catch (_: SecurityException) {
                Result.failure(Esp32LegacyClient.BoardError("系统拒绝访问安全存储。"))
            }
            if (!Thread.currentThread().isInterrupted) main.post {
                if (isDestroyed || isFinishing) return@post
                busy = false
                result.fold(complete) { showMessage(it.message.orEmpty(), true) }
                updateControls()
            }
        }
    }

    private fun resetBoardStatus() {
        boardStatus = null
        showMessage("尚未检测开发板。")
        updateControls()
    }

    private fun showBoardStatus(status: Esp32LegacyClient.Status, headline: String = "", storageNotice: String = "") {
        boardStatus = status
        val partition = status.partition.takeIf { it.matches(Regex("[A-Za-z0-9_-]{1,24}")) } ?: "未知"
        val seed = when {
            status.seedBuiltin -> "老钥匙算法已内置（无需 bydseed.bin）"
            status.hasSeed -> "种子表已就绪（${status.seedSize} B）"
            else -> "旧版固件缺少种子表（建议升级固件）"
        }
        val key = when {
            status.keyFamily == "dk" && status.dkReady -> "当前激活：新钥匙（DK）已就绪"
            status.keyFamily == "legacy" && status.ready -> "当前激活：老钥匙已就绪"
            status.ready -> "老钥匙已保存，未确认启用"
            status.dkReady -> "新钥匙（DK）已就绪"
            else -> "钥匙未就绪"
        }
        val support = when {
            !status.storageReady -> "钥匙存储待恢复，请重启并核对板上配置。"
            status.keyWriteVersion != 1 -> "请先升级至 v2.3.0 或更新固件，再写入钥匙。"
            else -> ""
        }
        showMessage(listOf(headline.ifEmpty { key }, "已连接 · 分区 $partition", seed, support, storageNotice)
            .filter { it.isNotEmpty() }.joinToString("\n"), support.isNotEmpty())
    }

    private fun showMessage(text: String, error: Boolean = false) {
        boardMessage.text = text
        boardMessage.setTextColor(if (error) ERROR else MUTED)
        if (completion.visibility == View.VISIBLE) {
            completionMessage.text = text
            completionMessage.setTextColor(if (error) ERROR else MUTED)
            completionMessage.visibility = View.VISIBLE
        }
    }

    private fun updateControls() {
        val phoneValid = LegacyKeyConfig.validPhone(phone.text.toString())
        val passwordValid = LegacyKeyConfig.validPassword(password.text.toString())
        phoneHelp.visibility = if (phoneValid) View.GONE else View.VISIBLE
        passwordHelp.text = if (passwordValid) "已输入 28 位" else "请输入 28 位十六进制字符。"

        val dkMacValid = LegacyKeyConfig.normalizeMac(dkMac.text.toString()) != null
        val dkSlotInt = dkSlot.text.toString().trim().toIntOrNull()
        val dkSlotValid = dkSlotInt != null && dkSlotInt in 0..255
        val dkRaw = dkKeyInput.text.toString().trim()
        val dkHexValid = dkRaw.length in 2..64 && dkRaw.length % 2 == 0 && dkRaw.matches(Regex("[0-9a-fA-F]+"))
        dkKeyHelp.text = when {
            dkHexValid -> "已输入 ${dkRaw.length / 2} 字节（${dkRaw.length} hex）"
            else -> "请输入 2–64 位偶数长度十六进制 DK 密钥。"
        }
        dkKeyHelp.setTextColor(if (dkHexValid) MUTED else ERROR)

        val idle = !busy
        val keyIdle = idle && !keyCacheBusy && !qrRunning
        tabFlasherBtn.isEnabled = idle || showingFlasher
        val hasMac = LegacyKeyConfig.normalizeMac(mac.text.toString()) != null
        listOf(lanMode, ip, lanCode, detect).forEach { it.isEnabled = idle }
        listOf(mac, phone, password, bleOnly, legacyAddrType, showPassword, dkMac, dkAddrType, dkSlot, dkKeyInput, showDkKey, modeLegacyBtn, modeDkBtn)
            .forEach { it.isEnabled = keyIdle }
        write.isEnabled = if (editingDkMode) {
            keyIdle && dkMacValid && dkSlotValid && dkHexValid
        } else {
            keyIdle && hasMac && phoneValid && passwordValid
        }
        val hasKeyData = hasSavedLegacyKey || hasSavedDkKey || mac.length() > 0 || phone.length() > 0 ||
            password.length() > 0 || dkMac.length() > 0 || dkSlot.length() > 0 || dkKeyInput.length() > 0 ||
            phoneCandBox.childCount > 0
        clearKey.visibility = if (hasKeyData) View.VISIBLE else View.GONE
        clearKey.isEnabled = keyIdle && hasKeyData
        listOf(detect, write, clearKey).forEach { it.alpha = if (it.isEnabled) 1f else .5f }
        qrStartBtn.isEnabled = idle && !keyCacheBusy
        qrStartBtn.alpha = if (qrStartBtn.isEnabled) 1f else .5f
        qrCancelBtn.visibility = if (qrRunning) View.VISIBLE else View.GONE
    }

    override fun onDestroy() {
        flasherPanel.onDestroy()
        WatchQrManager.detach(qrListener)
        currentQrBitmap = null
        pendingScan = null
        executor.shutdownNow()
        main.removeCallbacksAndMessages(null)
        listOf(mac, phone, password, lanCode).forEach { it.text.clear() }
        super.onDestroy()
    }

    private fun watchEdits(vararg fields: EditText, changed: () -> Unit) {
        fields.forEach { field ->
            field.addTextChangedListener(object : TextWatcher {
                override fun beforeTextChanged(text: CharSequence?, start: Int, count: Int, after: Int) = Unit
                override fun onTextChanged(text: CharSequence?, start: Int, before: Int, count: Int) = changed()
                override fun afterTextChanged(text: Editable?) = Unit
            })
        }
    }

    private fun card(parent: LinearLayout, title: String): LinearLayout = column().apply {
        background = shape(PANEL, EDGE, 20)
        setPadding(dp(16), dp(16), dp(16), dp(16))
        addView(label(title, 18, TEXT, true))
        add(parent, this, 12)
    }

    private fun field(parent: LinearLayout, name: String, placeholder: String, type: Int): EditText {
        val field = EditText(this).apply {
            id = View.generateViewId()
            inputType = type
            imeOptions = EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING or EditorInfo.IME_ACTION_NEXT
            isSaveEnabled = false
            isSingleLine = true
            if (type == SECRET_INPUT) transformationMethod = PasswordTransformationMethod.getInstance()
            hint = placeholder
            setTextColor(TEXT)
            setHintTextColor(MUTED)
            textSize = 15f
            minHeight = dp(48)
            background = shape(BACKGROUND, EDGE, 13)
            setPadding(dp(12), dp(8), dp(12), dp(8))
        }
        add(parent, label(name, 14, TEXT, true).apply { labelFor = field.id }, 12)
        add(parent, field, 6)
        return field
    }

    private fun button(title: String, primary: Boolean = false, action: () -> Unit) = Button(this).apply {
        text = title
        textSize = 14f
        isAllCaps = false
        setTextColor(if (primary) BACKGROUND else TEXT)
        minHeight = dp(48)
        setPadding(dp(14), dp(8), dp(14), dp(8))
        background = RippleDrawable(ColorStateList.valueOf(0x30FFFFFF),
            shape(if (primary) ACCENT else PANEL, if (primary) 0 else EDGE, 13), shape(Color.WHITE, 0, 13))
        setOnClickListener { action() }
    }

    private fun column() = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }

    private fun label(value: String, size: Int, color: Int, bold: Boolean = false) = TextView(this).apply {
        text = value
        textSize = size.toFloat()
        setTextColor(color)
        if (bold) typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
    }

    private fun add(parent: LinearLayout, view: View, top: Int) {
        parent.addView(view, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(top) })
    }

    private fun shape(fill: Int, border: Int, radius: Int) = GradientDrawable().apply {
        setColor(fill)
        cornerRadius = dp(radius).toFloat()
        if (border != 0) setStroke(dp(1), border)
    }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density + .5f).toInt()

    companion object {
        private val keyCacheExecutor = Executors.newSingleThreadExecutor()
        private const val BACKGROUND = 0xff0d141b.toInt()
        private const val PANEL = 0xff17232d.toInt()
        private const val EDGE = 0xff2b3a46.toInt()
        private const val TEXT = 0xfff2f4ee.toInt()
        private const val MUTED = 0xffa2b2bf.toInt()
        private const val ACCENT = 0xfff6bd77.toInt()
        private const val ERROR = 0xffffa698.toInt()
        private const val SECRET_INPUT = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
    }
}
