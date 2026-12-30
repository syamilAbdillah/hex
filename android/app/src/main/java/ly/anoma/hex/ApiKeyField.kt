package ly.anoma.hex

import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import ly.anoma.hex.speech.CloudKey

/** Enters or replaces the DeepSeek API key. A saved key is never shown again. */
@Composable internal fun ApiKeyField(modifier: Modifier = Modifier) {
    val context = LocalContext.current
    val store = remember(context) { CloudKey(context) }
    var saved by remember { mutableStateOf(store.saved) }
    var draft by remember { mutableStateOf("") }
    OutlinedTextField(value = draft, onValueChange = { draft = it }, modifier = modifier.fillMaxWidth(), singleLine = true,
        label = { Text(stringResource(R.string.cloud_key_title)) },
        supportingText = { Text(stringResource(if (saved) R.string.cloud_key_saved else R.string.cloud_key_detail)) },
        visualTransformation = PasswordVisualTransformation(),
        keyboardOptions = KeyboardOptions(autoCorrectEnabled = false, keyboardType = KeyboardType.Password),
        trailingIcon = {
            if (draft.isNotBlank()) TextButton(onClick = { store.write(draft); draft = ""; saved = store.saved }) {
                Text(stringResource(R.string.cloud_key_save))
            } else if (saved) TextButton(onClick = { store.write(""); saved = false }) {
                Text(stringResource(R.string.cloud_key_remove))
            }
        })
}
