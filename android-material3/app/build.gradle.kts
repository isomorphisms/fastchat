import java.security.MessageDigest
import java.util.zip.ZipFile

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}
android {
    namespace = "org.isomorphisms.fastchat.material3"
    compileSdk = 34
    defaultConfig {
        applicationId = "org.isomorphisms.fastchat.material3"
        minSdk = 26
        targetSdk = 34
        versionCode = 1
        versionName = "0.1.0-m3"
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
        testApplicationId = "org.isomorphisms.fastchat.material3.debug.test"
    }
    signingConfigs {
        create("publicDevelopment") {
            storeFile = rootProject.file("signing/fastchat-material3-dev.jks")
            storePassword = "fastchat-development"
            keyAlias = "fastchat-material3-dev"
            keyPassword = "fastchat-development"
        }
    }
    buildTypes {
        debug {
            applicationIdSuffix = ".debug"
            signingConfig = signingConfigs.getByName("publicDevelopment")
            ndk { abiFilters += setOf("armeabi-v7a", "x86_64") }
        }
        release {
            ndk { abiFilters += "armeabi-v7a" }
            isMinifyEnabled = true
            isShrinkResources = true
            signingConfig = signingConfigs.getByName("publicDevelopment")
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
    sourceSets.getByName("debug").jniLibs.srcDir(rootProject.file("pair/build/jni"))
    buildFeatures { compose = true }
}
dependencies {
    implementation(project(":core"))
    val compose = platform("androidx.compose:compose-bom:2024.09.02")
    implementation(compose)
    androidTestImplementation(compose)
    implementation("androidx.activity:activity-compose:1.9.2")
    implementation("androidx.lifecycle:lifecycle-runtime-compose:2.8.6")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.foundation:foundation")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.8.1")
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.jetbrains.kotlinx:kotlinx-coroutines-test:1.8.1")
    androidTestImplementation("androidx.compose.ui:ui-test-junit4")
    androidTestImplementation("androidx.test.ext:junit:1.2.1")
    androidTestImplementation("androidx.test:runner:1.6.2")
    debugImplementation("androidx.compose.ui:ui-test-manifest")
}

val m3Id = "org.isomorphisms.fastchat.material3"
val m3Runner = "androidx.test.runner.AndroidJUnitRunner"
val debugApk = layout.buildDirectory.file("outputs/apk/debug/app-debug.apk")
val testApk = layout.buildDirectory.file("outputs/apk/androidTest/debug/app-debug-androidTest.apk")
val pairReceipt = layout.buildDirectory.file("reports/m3-debug-pair.tsv")

fun apkDigest(apk: File) = MessageDigest.getInstance("SHA-256")
    .digest(apk.readBytes()).joinToString("") { "%02x".format(it) }

fun runTool(vararg args: String): String {
    val process = ProcessBuilder(*args).redirectErrorStream(true).start()
    val output = process.inputStream.bufferedReader().readText()
    check(process.waitFor() == 0) { "${args.first()} failed: $output" }
    return output
}

tasks.register("verifyM3Apk") {
    dependsOn("assembleRelease", "assembleDebug", "assembleDebugAndroidTest")
    doLast {
        val apk = layout.buildDirectory.file("outputs/apk/release/app-release.apk").get().asFile
        val tools = android.sdkDirectory.resolve("build-tools/34.0.0")
        val aapt = tools.resolve("aapt2").path
        val expected = "aa9151e3922fa4795987c3655bc7aa4712620f1d94c24a2075acd7b29d8ac86e"
        fun verifyIdentity(file: File, id: String, debug: Boolean, test: Boolean = false) {
            val signer = runTool(tools.resolve("apksigner").path, "verify", "--verbose", "--print-certs", file.path)
            val certificates = Regex("Signer #\\d+ certificate SHA-256 digest: ([a-f0-9]+)")
                .findAll(signer).map { it.groupValues[1] }.toList()
            check(certificates == listOf(expected)) { "Unexpected development signer: $signer" }
            val badging = runTool(aapt, "dump", "badging", file.path)
            check(badging.contains("package: name='$id'")) { badging }
            check((badging.contains("sdkVersion:'26'") || badging.contains("minSdkVersion:'26'")) &&
                badging.contains("targetSdkVersion:'34'")) { badging }
            check(badging.contains("application-debuggable") == debug) { badging }
            // AGP's generated instrumentation manifest has no version of its own.
            if (!test) check(badging.contains("versionCode='1' versionName='0.1.0-m3'")) { badging }
        }
        verifyIdentity(apk, m3Id, debug = false)
        val debug = debugApk.get().asFile
        val test = testApk.get().asFile
        verifyIdentity(debug, "$m3Id.debug", debug = true)
        verifyIdentity(test, "$m3Id.debug.test", debug = true, test = true)
        val manifest = runTool(aapt, "dump", "xmltree", "--file", "AndroidManifest.xml", test.path)
        check(manifest.lineSequence().any { it.contains(":targetPackage") && it.contains("\"$m3Id.debug\"") } &&
            manifest.lineSequence().any { it.contains(":name") && it.contains("\"$m3Runner\"") }) { manifest }
        ZipFile(debug).use { zip ->
            for (abi in listOf("armeabi-v7a", "x86_64")) {
                check(zip.getEntry("lib/$abi/libfcdraw.so") != null) { "Debug APK missing $abi FC-D1 renderer" }
                check(zip.getEntry("lib/$abi/libandroidx.graphics.path.so") != null) { "Debug APK missing $abi graphics payload" }
            }
        }
        val nativeSizes = mutableListOf<String>()
        val nativeEntries = ZipFile(apk).use { zip ->
            zip.entries().asSequence().filter { it.name.startsWith("lib/") && it.name.endsWith(".so") }.map { entry ->
                val extracted = layout.buildDirectory.file("reports/native/${entry.name}").get().asFile
                extracted.parentFile.mkdirs()
                zip.getInputStream(entry).use { input -> extracted.outputStream().use { output -> input.copyTo(output) } }
                val header = runTool("readelf", "--file-header", extracted.path)
                check(Regex("Class:\\s+ELF32").containsMatchIn(header) && Regex("Machine:\\s+ARM\\s").containsMatchIn(header)) {
                    "Native payload does not match A1 ARM32: ${entry.name}\n$header"
                }
                val sections = runTool("readelf", "--sections", extracted.path)
                check(!Regex("\\.(debug_|zdebug_|symtab)").containsMatchIn(sections)) { "Unstripped native dependency: ${entry.name}" }
                val original = layout.buildDirectory.file("intermediates/merged_native_libs/release/mergeReleaseNativeLibs/out/${entry.name}").get().asFile
                nativeSizes += "${entry.name}\t${if (original.isFile) original.length().toString() else "UNKNOWN"}\t${entry.size}"
                entry.name
            }.toList()
        }
        check("lib/armeabi-v7a/libandroidx.graphics.path.so" in nativeEntries &&
            nativeEntries.all { it.startsWith("lib/armeabi-v7a/") }) { "Missing or unexpected A1 payload: $nativeEntries" }
        check(nativeEntries.none { it.endsWith("/libfcdraw.so") }) { "Test-only renderer entered release" }
        val digest = apkDigest(apk)
        val source = runTool("git", "-C", rootProject.projectDir.parentFile.path, "rev-parse", "HEAD").trim()
        val dirty = runTool("git", "-C", rootProject.projectDir.parentFile.path, "status", "--porcelain").isNotBlank()
        val receipt = layout.buildDirectory.file("reports/m3-artifact.tsv").get().asFile
        receipt.parentFile.mkdirs()
        receipt.resolveSibling("m3-native-sizes.tsv").writeText("path\tpre_strip_bytes\tapk_native_bytes\n" + nativeSizes.joinToString("\n") + "\n")
        receipt.writeText("field\tvalue\nsource_commit\t$source\nsource_dirty\t$dirty\napk_bytes\t${apk.length()}\napk_sha256\t$digest\nsigner_sha256\t$expected\napplication_id\torg.isomorphisms.fastchat.material3\nversion_code\t1\nabi\tarmeabi-v7a\nnative_entries\t${nativeEntries.joinToString(",")}\nbuild\tPASS\npackage\tPASS\ninstallation\tNOT_RUN\nlaunch\tNOT_RUN\nphysical_miro_a1\tNOT_RUN\n")
        pairReceipt.get().asFile.writeText(buildString {
            appendLine("field\tvalue")
            appendLine("source_commit\t$source")
            appendLine("source_dirty\t$dirty")
            appendLine("target_variant\tdebug")
            appendLine("target_package\t$m3Id.debug")
            appendLine("target_version_code\t1")
            appendLine("target_version_name\t0.1.0-m3")
            appendLine("target_sha256\t${apkDigest(debug)}")
            appendLine("test_variant\tdebugAndroidTest")
            appendLine("test_package\t$m3Id.debug.test")
            appendLine("test_runner\t$m3Runner")
            appendLine("test_sha256\t${apkDigest(test)}")
            appendLine("shared_signer_sha256\t$expected")
        })
        println(receipt.readText())
        println(pairReceipt.get().asFile.readText())
    }
}

// Consume the exact verified pair without rebuilding it or resolving the Gradle device-test stack.
tasks.register("runM3EmulatorTests") {
    doLast {
        val receipt = pairReceipt.get().asFile
        val fields = receipt.readLines().associate { it.substringBefore('\t') to it.substringAfter('\t') }
        val debug = debugApk.get().asFile
        val test = testApk.get().asFile
        check(fields["source_commit"] == runTool("git", "-C", rootProject.projectDir.path, "rev-parse", "HEAD").trim())
        check(fields["target_sha256"] == apkDigest(debug) && fields["test_sha256"] == apkDigest(test))
        fun adb(vararg args: String) = runTool(android.sdkDirectory.resolve("platform-tools/adb").path,
            "-s", "emulator-5554", *args).trim()
        val sdk = adb("shell", "getprop", "ro.build.version.sdk")
        val abi = adb("shell", "getprop", "ro.product.cpu.abi")
        val fingerprint = adb("shell", "getprop", "ro.build.fingerprint")
        val emulator = listOf("ro.boot.qemu", "ro.kernel.qemu").any { adb("shell", "getprop", it) == "1" }
        check(sdk == "34" && abi == "x86_64" && emulator) {
            "Expected the API 34 x86_64 emulator, found $sdk $abi $fingerprint"
        }
        for (file in listOf(debug, test)) {
            val installed = adb("install", "-r", "-t", file.path)
            check(installed.lineSequence().any { it.trim() == "Success" }) { installed }
        }
        val component = "$m3Id.debug.test/$m3Runner"
        val runners = adb("shell", "pm", "list", "instrumentation")
        check(runners.contains("instrumentation:$component (target=$m3Id.debug)")) { runners }
        fun exercise(phase: String, expected: Set<String>, vararg options: String): Int {
            val output = adb("shell", "am", "instrument", "-w", "-r", "-e", "restart", phase, *options, component)
            receipt.resolveSibling("m3-instrumentation-$phase.txt").writeText(output)
            println(output)
            // Android's shell can exit zero on test failure, a runner crash, or an empty suite.
            val count = Regex("""(?m)^OK \(([1-9]\d*) tests?\)\s*$""").find(output)?.groupValues?.get(1)?.toInt()
            val codes = Regex("""(?m)^INSTRUMENTATION_STATUS_CODE: (-?\d+)""").findAll(output)
                .map { it.groupValues[1].toInt() }.toList()
            check(count != null && codes.count { it == 0 } == count && codes.all { it == 1 || it == 0 } &&
                output.endsWith("INSTRUMENTATION_CODE: -1")) { "No complete passing instrumentation run" }
            val methods = output.lineSequence().filter { it.startsWith("INSTRUMENTATION_STATUS: test=") }
                .map { it.substringAfter("test=").trim() }.toSet()
            check(methods.containsAll(expected)) { "Missing $phase cases: ${expected - methods}" }
            return count
        }
        val first = exercise("before", setOf(
            "samePlainTextSameViewport",
            "presentFrozenShortReply",
            "readingGestureAfterSendWinsOverLateAdmission",
            "refusedPromptRemainsEditableOnTheSameController",
            "stopAndRestart", "twoIndependentRepliesSurviveRestart",
            "manualRetrySurvivesRecreationAndTwoViewsShareOnlyTheirConversation",
            "unicodeInputSurvivesStateRestorationAndSendsExactText",
            "failedDurableSendKeepsDraft",
            "completedOnlyStateUpdatesAndUncertainRetryRemainVisible",
            "longThreadKeepsOlderReadingPositionDuringUpdates",
            "recreationWhileWaitingForAdmissionDoesNotResubmitOrClearANewerDraft",
        ))
        val screenshot = receipt.resolveSibling("fc-d1-short.png")
        adb("pull", "/sdcard/Android/data/$m3Id.debug/files/fc-d1-short.png", screenshot.path)
        check(screenshot.length() > 0)
        for (name in listOf("paired-native.png", "paired-compose.png", "paired-draw.tsv")) {
            val destination = receipt.resolveSibling(name)
            adb("pull", "/sdcard/Android/data/$m3Id.debug/files/$name", destination.path)
            check(destination.length() > 0)
        }
        val trials = receipt.resolveSibling("paired-draw.tsv").readLines().drop(1).map { it.split('\t') }
        check(trials.size == 14 && trials.map { it.subList(3, 7) }.distinct().size == 1)
        trials.chunked(2).forEachIndexed { i, pair ->
            check(pair.map { it[0].toInt() } == listOf(i, i) && pair.map { it[1] } == listOf("0", "1"))
            check(pair.map { it[2] } == if (i % 2 == 0) listOf("native", "compose") else listOf("compose", "native"))
        }
        // Start a new process with the same app-private files. Keep the debug installation intact.
        adb("shell", "am", "force-stop", "$m3Id.debug")
        val restartMethods = setOf("stopAndRestart", "twoIndependentRepliesSurviveRestart")
        val recovered = exercise("after", restartMethods, "-e", "class",
            restartMethods.joinToString(",") { "$m3Id.AndroidReplayTest#$it" })
        val count = first + recovered
        receipt.resolveSibling("m3-emulator.tsv").writeText(receipt.readText() +
            "emulator_api\t$sdk\nemulator_abi\t$abi\nemulator_fingerprint\t$fingerprint\n" +
            "initial_cases\t$first\nrecovery_cases\t$recovered\npassed_tests\t$count\nemulator_instrumentation\tPASS\nphysical_miro_a1\tNOT_RUN\n")
    }
}
