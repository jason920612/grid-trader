package io.gridtrader.app;

import android.graphics.Color;
import android.os.Bundle;
import android.util.Log;
import android.view.View;
import android.webkit.ClientCertRequest;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import androidx.activity.EdgeToEdge;
import androidx.activity.SystemBarStyle;
import androidx.core.view.WindowCompat;
import androidx.core.view.WindowInsetsControllerCompat;
import com.getcapacitor.Bridge;
import com.getcapacitor.BridgeActivity;
import com.getcapacitor.BridgeWebViewClient;
import java.io.InputStream;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.cert.Certificate;
import java.security.cert.X509Certificate;
import java.util.Enumeration;

public class MainActivity extends BridgeActivity {

    private static final String TAG = "GridTraderMTLS";
    private static final String VPS_HOST = BuildConfig.VPS_HOST;
    private static final String VPS_URL = BuildConfig.VPS_URL;
    private static final String P12_PASS = BuildConfig.MTLS_P12_PASS;
    private static final int BG_DARK = Color.parseColor("#08090B");

    private PrivateKey clientPrivateKey;
    private X509Certificate[] clientCertChain;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        loadClientCertificate();
        super.onCreate(savedInstanceState);

        // Dark status bar & navigation bar with white icons, plus native safe-area insets
        EdgeToEdge.enable(
            this,
            SystemBarStyle.dark(BG_DARK),
            SystemBarStyle.dark(BG_DARK)
        );
        View decorView = getWindow().getDecorView();
        decorView.setBackgroundColor(BG_DARK);
        WindowInsetsControllerCompat controller = WindowCompat.getInsetsController(getWindow(), decorView);
        if (controller != null) {
            controller.setAppearanceLightStatusBars(false);
            controller.setAppearanceLightNavigationBars(false);
        }

        // Note: Capacitor 9's built-in SystemBars plugin already handles systemBars,
        // displayCutout, and IME (keyboard) insets on decorView. Applying IME insets again
        // on android.R.id.content causes double bottom padding (a huge black gap above the keyboard).
        View contentView = findViewById(android.R.id.content);
        if (contentView != null) {
            contentView.setBackgroundColor(BG_DARK);
        }

        if (bridge != null && bridge.getWebView() != null) {
            bridge.getWebView().setBackgroundColor(BG_DARK);
            bridge.getWebView().stopLoading();
            bridge.setWebViewClient(new MtlsBridgeWebViewClient(bridge));
            WebView.clearClientCertPreferences(() -> runOnUiThread(() -> {
                if (bridge != null && bridge.getWebView() != null) {
                    bridge.getWebView().loadUrl(VPS_URL);
                }
            }));
        }
    }

    private void loadClientCertificate() {
        try (InputStream is = getResources().openRawResource(R.raw.client_android)) {
            KeyStore ks = KeyStore.getInstance("PKCS12");
            char[] password = P12_PASS.toCharArray();
            ks.load(is, password);
            Enumeration<String> aliases = ks.aliases();
            while (aliases.hasMoreElements()) {
                String alias = aliases.nextElement();
                if (ks.isKeyEntry(alias)) {
                    PrivateKey pk = (PrivateKey) ks.getKey(alias, password);
                    Certificate[] chain = ks.getCertificateChain(alias);
                    if (pk != null && chain != null && chain.length > 0) {
                        X509Certificate[] x509Chain = new X509Certificate[chain.length];
                        for (int i = 0; i < chain.length; i++) {
                            x509Chain[i] = (X509Certificate) chain[i];
                        }
                        clientPrivateKey = pk;
                        clientCertChain = x509Chain;
                        Log.i(TAG, "Loaded mTLS client certificate chain (" + x509Chain.length + " certs)");
                        return;
                    }
                }
            }
        } catch (Exception e) {
            Log.e(TAG, "Failed to load mTLS client certificate", e);
        }
    }

    private class MtlsBridgeWebViewClient extends BridgeWebViewClient {
        MtlsBridgeWebViewClient(Bridge bridge) {
            super(bridge);
        }

        @Override
        public void onReceivedClientCertRequest(WebView view, ClientCertRequest request) {
            if (VPS_HOST.equals(request.getHost()) && clientPrivateKey != null && clientCertChain != null) {
                request.proceed(clientPrivateKey, clientCertChain);
                return;
            }
            super.onReceivedClientCertRequest(view, request);
        }

        @Override
        public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
            if (request.isForMainFrame()) {
                view.loadUrl("file:///android_asset/public/offline.html");
                return;
            }
            super.onReceivedError(view, request, error);
        }
    }
}
