const nativeJq = require('node-gyp-build')(require('path').join(__dirname, '..'))
nativeJq.setCacheSize(1000)

const formatFilter = (filter, {enableEnv = false} = {}) => {
  // Escape single quotes only if they are opening or closing a string
  let formattedFilter = filter.replace(/(^|\s)'(?!\s|")|(?<!\s|")'(\s|$)/g, '$1"$2');
  // Conditionally enable access to env
  return enableEnv ? formattedFilter : `def env: {}; {} as $ENV | ${formattedFilter}`;
}


// A template render runs many expressions over one input. Stringifying it once per render
// instead of once per expression saves most of the render's main-thread time on large inputs.
// Lazy, so a stringify error is still caught by exec / execAsync like before.
class SerializedInput {
  constructor(object) {
    this.object = object;
    this.done = false;
  }

  get json() {
    if (!this.done) {
      this.value = JSON.stringify(this.object);
      this.done = true;
    }
    return this.value;
  }
}
const serializeInput = (object) => (object instanceof SerializedInput ? object : new SerializedInput(object));
const toJson = (object) => (object instanceof SerializedInput ? object.json : JSON.stringify(object));

class JqExecError extends Error {
}

class JqExecCompileError extends JqExecError {
}

const exec = (object, filter, {enableEnv = false, throwOnError = false} = {}) => {
  try {
    const data = nativeJq.execSync(toJson(object), formatFilter(filter, {enableEnv}))

    return data?.value;
  } catch (err) {
    if (throwOnError) {
      throw new (err?.message?.startsWith('jq: compile error') ? JqExecCompileError : JqExecError)(err.message);
    }
    return null
  }
}

const execAsync = async (object, filter, {enableEnv = false, throwOnError = false, timeoutSec} = {}) => {
  try {
    // Resolves with the result's JSON text, or undefined when the filter produced no output.
    const json = await nativeJq.execAsync(toJson(object), formatFilter(filter, {enableEnv}), timeoutSec)
    return json === undefined ? undefined : JSON.parse(json);
  } catch (err) {
    if (throwOnError) {
      throw new (err?.message?.startsWith('jq: compile error') ? JqExecCompileError : JqExecError)(err.message);
    }
    return null
  }
}
module.exports = {
  exec,
  execAsync,
  setCacheSize: nativeJq.setCacheSize,
  getStats: nativeJq.getStats,
  serializeInput,
  JqExecError,
  JqExecCompileError,
};
