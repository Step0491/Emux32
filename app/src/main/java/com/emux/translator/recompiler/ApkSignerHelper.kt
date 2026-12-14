package com.emux.translator.recompiler

import android.content.Context
import com.android.apksig.ApkSigner
import org.bouncycastle.asn1.x500.X500Name
import org.bouncycastle.cert.jcajce.JcaX509CertificateConverter
import org.bouncycastle.cert.jcajce.JcaX509v3CertificateBuilder
import org.bouncycastle.operator.jcajce.JcaContentSignerBuilder
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.math.BigInteger
import java.security.KeyPairGenerator
import java.security.KeyStore
import java.security.PrivateKey
import java.security.SecureRandom
import java.security.cert.X509Certificate
import java.util.Date

object ApkSignerHelper {
    private const val KEYSTORE_FILE = "emux_recompiler_signing.p12"
    private const val KEYSTORE_PASS = "emux32_recompiler"
    private const val KEY_ALIAS = "emux64"

    private fun getOrCreateKeyMaterial(context: Context): Pair<PrivateKey, X509Certificate> {
        val ksFile = File(context.filesDir, KEYSTORE_FILE)
        val ks = KeyStore.getInstance("PKCS12")
        val passChars = KEYSTORE_PASS.toCharArray()

        if (ksFile.exists()) {
            FileInputStream(ksFile).use { fis ->
                ks.load(fis, passChars)
            }
            val key = ks.getKey(KEY_ALIAS, passChars) as? PrivateKey
            val cert = ks.getCertificate(KEY_ALIAS) as? X509Certificate
            if (key != null && cert != null) {
                return key to cert
            }
        }

        val kpg = KeyPairGenerator.getInstance("RSA")
        kpg.initialize(2048, SecureRandom())
        val keyPair = kpg.generateKeyPair()

        val now = System.currentTimeMillis()
        val notBefore = Date(now - 86_400_000L)
        val notAfter = Date(now + 3650L * 86_400_000L)
        val serial = BigInteger(64, SecureRandom())
        val subject = X500Name("CN=Emux32 Recompiler, O=Emux, C=IT")

        val certBuilder = JcaX509v3CertificateBuilder(
            subject,
            serial,
            notBefore,
            notAfter,
            subject,
            keyPair.public
        )
        val signer = JcaContentSignerBuilder("SHA256withRSA").build(keyPair.private)
        val cert = JcaX509CertificateConverter().getCertificate(certBuilder.build(signer))

        ks.load(null, passChars)
        ks.setKeyEntry(KEY_ALIAS, keyPair.private, passChars, arrayOf(cert))
        FileOutputStream(ksFile).use { fos ->
            ks.store(fos, passChars)
        }

        return keyPair.private to cert
    }

    fun signApk(context: Context, inputUnsignedApk: File, outputSignedApk: File, minSdkVersion: Int = 24) {
        val (privateKey, cert) = getOrCreateKeyMaterial(context)
        val signerConfig = ApkSigner.SignerConfig.Builder(
            KEY_ALIAS,
            privateKey,
            listOf(cert)
        ).build()

        val apkSigner = ApkSigner.Builder(listOf(signerConfig))
            .setInputApk(inputUnsignedApk)
            .setOutputApk(outputSignedApk)
            .setMinSdkVersion(minSdkVersion)
            .setV1SigningEnabled(true)
            .setV2SigningEnabled(true)
            .setV3SigningEnabled(true)
            .build()

        apkSigner.sign()
    }
}
