// Names that nothing declares, which no unit test notices in code that needs a browser. Not a matter of style.
import globals from 'globals';

export default [{
  files: ['**/*.js'],
  languageOptions: { ecmaVersion: 'latest', sourceType: 'module', globals: { ...globals.browser, ...globals.worker } },
  rules: { 'no-undef': 'error', 'no-const-assign': 'error', 'no-dupe-keys': 'error' },
}];
